#include "frontend/typechecker.hpp"

#include <algorithm>
#include <unordered_set>

namespace yk {
namespace {

// 静态扫描 AST 表达式，收集直接用于 is / !is / as / as? / when is 的类型参数名，以及静态调用的泛型函数名
void scanExprRuntimeTypeParams(const AstExpr* expr, const std::unordered_set<std::string>& paramNames, std::unordered_set<std::string>& outUsedParams, std::vector<std::pair<std::string, std::vector<std::string>>>& outGenericCalls) {
    if (!expr) {
        return;
    }
    auto checkTypeName = [&](const AstTypeName& tn) {
        if (tn.typeArgs.empty() && !tn.isFuncType && paramNames.count(tn.name)) {
            outUsedParams.insert(tn.name);
        }
    };
    if (expr->kind == AstExpr::Kind::TypeCheck || expr->kind == AstExpr::Kind::TypeCast) {
        checkTypeName(expr->targetType);
    }
    if (expr->kind == AstExpr::Kind::Call && expr->callee) {
        std::string calleeName;
        if (expr->callee->kind == AstExpr::Kind::Ident) {
            calleeName = expr->callee->name;
        } else if (expr->callee->kind == AstExpr::Kind::MemberAccess || expr->callee->kind == AstExpr::Kind::SafeMemberAccess) {
            calleeName = expr->callee->name;
        }
        if (!calleeName.empty()) {
            std::vector<std::string> forwarded;
            for (const auto& ta : expr->callTypeArgs) {
                if (ta.typeArgs.empty() && !ta.isFuncType && paramNames.count(ta.name)) {
                    forwarded.push_back(ta.name);
                } else {
                    forwarded.push_back("");
                }
            }
            outGenericCalls.push_back({calleeName, std::move(forwarded)});
        }
    }
    scanExprRuntimeTypeParams(expr->object.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->indexExpr.get(), paramNames, outUsedParams, outGenericCalls);
    for (const auto& ia : expr->indexArgs) {
        scanExprRuntimeTypeParams(ia.get(), paramNames, outUsedParams, outGenericCalls);
    }
    scanExprRuntimeTypeParams(expr->operand.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->lhs.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->rhs.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->callee.get(), paramNames, outUsedParams, outGenericCalls);
    for (const auto& ca : expr->callArgs) {
        scanExprRuntimeTypeParams(ca.value.get(), paramNames, outUsedParams, outGenericCalls);
    }
    scanExprRuntimeTypeParams(expr->trailingLambda.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->lambdaBody.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->cond.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->thenBranch.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->elseBranch.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->whenSubject.get(), paramNames, outUsedParams, outGenericCalls);
    for (const auto& e : expr->whenEntries) {
        for (const auto& c : e.conditions) {
            if (c.kind == AstWhenCondition::Kind::IsType || c.kind == AstWhenCondition::Kind::NotIsType) {
                checkTypeName(c.typeAnnot);
            }
            scanExprRuntimeTypeParams(c.expr.get(), paramNames, outUsedParams, outGenericCalls);
        }
        scanExprRuntimeTypeParams(e.body.get(), paramNames, outUsedParams, outGenericCalls);
    }
    for (const auto& s : expr->stmts) {
        if (!s) {
            continue;
        }
        scanExprRuntimeTypeParams(s->initExpr.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->delegateExpr.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->target.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->value.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->cond.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->body.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->iterable.get(), paramNames, outUsedParams, outGenericCalls);
        scanExprRuntimeTypeParams(s->expr.get(), paramNames, outUsedParams, outGenericCalls);
        if (s->localFunc && s->localFunc->body) {
            scanExprRuntimeTypeParams(s->localFunc->body.get(), paramNames, outUsedParams, outGenericCalls);
        }
    }
    scanExprRuntimeTypeParams(expr->tailExpr.get(), paramNames, outUsedParams, outGenericCalls);
    scanExprRuntimeTypeParams(expr->returnValue.get(), paramNames, outUsedParams, outGenericCalls);
    for (const auto& te : expr->templateExprs) {
        scanExprRuntimeTypeParams(te.get(), paramNames, outUsedParams, outGenericCalls);
    }
}

bool isBareZeroedCallAst(const AstExpr* expr) {
    if (expr == nullptr || expr->kind != AstExpr::Kind::Call || !expr->callTypeArgs.empty() || expr->callee == nullptr) {
        return false;
    }
    if (expr->callee->kind == AstExpr::Kind::Ident) {
        return expr->callee->name == "zeroed";
    }
    if (expr->callee->kind == AstExpr::Kind::MemberAccess && expr->callee->name == "zeroed" && expr->callee->object != nullptr && expr->callee->object->kind == AstExpr::Kind::Ident && expr->callee->object->name == "std") {
        return true;
    }
    return false;
}

bool isNamedCallAst(const AstExpr* expr, const char* targetName) {
    if (expr == nullptr || expr->kind != AstExpr::Kind::Call || expr->callee == nullptr) {
        return false;
    }
    if (expr->callee->kind == AstExpr::Kind::Ident && expr->callee->name == targetName) {
        return true;
    }
    return expr->callee->kind == AstExpr::Kind::MemberAccess && expr->callee->name == targetName && expr->callee->object != nullptr && expr->callee->object->kind == AstExpr::Kind::Ident && expr->callee->object->name == "std";
}

bool isBareZeroArrayCallAst(const AstExpr* expr) {
    return isNamedCallAst(expr, "Array") && expr->callTypeArgs.empty() && expr->callArgs.size() == 1u && expr->trailingLambda == nullptr;
}

} // namespace

bool TypeChecker::astTypeUsesUnwrappedTypeParam(const AstTypeName& tn, const std::unordered_set<std::string>& tparams, std::string& outParam) {
    if (tn.isNullable || tn.isFuncType) {
        return false;
    }
    if (tn.typeArgs.empty() && tparams.count(tn.name)) {
        outParam = tn.name;
        return true;
    }
    for (const auto& ta : tn.typeArgs) {
        if (astTypeUsesUnwrappedTypeParam(ta, tparams, outParam)) {
            return true;
        }
    }
    return false;
}

void TypeChecker::analyzeGenericRuntimeTypeUsage() {
    auto checkTemplateZeroInit = [&](const AstExpr* root, const std::unordered_set<std::string>& pset, const std::string& file, const AstTypeName* retTypeAnnot) {
        if (root == nullptr || pset.empty()) {
            return;
        }
        auto scan = [&](auto& self, const AstExpr* e, const AstTypeName* activeRetType) -> void {
            if (e == nullptr) {
                return;
            }
            if (e->kind == AstExpr::Kind::Call) {
                std::string badTp;
                if (isNamedCallAst(e, "zeroed") && e->callTypeArgs.size() == 1u && astTypeUsesUnwrappedTypeParam(e->callTypeArgs[0], pset, badTp)) {
                    diagError(file, e->loc, "cannot call 'zeroed' with unconstrained type parameter '" + badTp + "'; provide an explicit initializer or concrete zero-initializable type");
                } else if (isNamedCallAst(e, "InlineArray") && e->callArgs.empty() && e->trailingLambda == nullptr && e->callTypeArgs.size() == 1u && astTypeUsesUnwrappedTypeParam(e->callTypeArgs[0], pset, badTp)) {
                    diagError(file, e->loc, "cannot construct zero-initialized 'InlineArray' with unconstrained type parameter '" + badTp + "'; provide an initializer lambda or concrete zero-initializable type");
                } else if (isNamedCallAst(e, "Array") && e->callArgs.size() == 1u && e->trailingLambda == nullptr && e->callTypeArgs.size() == 1u && astTypeUsesUnwrappedTypeParam(e->callTypeArgs[0], pset, badTp)) {
                    diagError(file, e->loc, "cannot construct zero-initialized 'Array' with unconstrained type parameter '" + badTp + "'; provide an initializer lambda or concrete zero-initializable type");
                }
            } else if (e->kind == AstExpr::Kind::Return && e->returnValue != nullptr && activeRetType != nullptr) {
                std::string badTp;
                if (isBareZeroedCallAst(e->returnValue.get()) && astTypeUsesUnwrappedTypeParam(*activeRetType, pset, badTp)) {
                    diagError(file, e->returnValue->loc, "cannot infer unconstrained type parameter '" + badTp + "' for 'zeroed()'; require a concrete zero-initializable type");
                } else if (isBareZeroArrayCallAst(e->returnValue.get()) && astTypeUsesUnwrappedTypeParam(*activeRetType, pset, badTp)) {
                    diagError(file, e->returnValue->loc, "cannot construct zero-initialized 'Array' with unconstrained type parameter '" + badTp + "'; provide an initializer lambda or concrete zero-initializable type");
                }
            }
            self(self, e->object.get(), nullptr);
            self(self, e->indexExpr.get(), nullptr);
            for (const auto& ia : e->indexArgs) {
                self(self, ia.get(), nullptr);
            }
            self(self, e->operand.get(), nullptr);
            self(self, e->lhs.get(), nullptr);
            self(self, e->rhs.get(), nullptr);
            self(self, e->callee.get(), nullptr);
            for (const auto& ca : e->callArgs) {
                self(self, ca.value.get(), nullptr);
            }
            self(self, e->trailingLambda.get(), nullptr);
            self(self, e->lambdaBody.get(), nullptr);
            self(self, e->cond.get(), nullptr);
            self(self, e->thenBranch.get(), activeRetType);
            self(self, e->elseBranch.get(), activeRetType);
            self(self, e->whenSubject.get(), nullptr);
            for (const auto& we : e->whenEntries) {
                for (const auto& wc : we.conditions) {
                    self(self, wc.expr.get(), nullptr);
                }
                self(self, we.body.get(), activeRetType);
            }
            for (const auto& s : e->stmts) {
                if (!s) {
                    continue;
                }
                if (s->kind == AstStmt::Kind::VarDecl && s->hasTypeAnnot && isBareZeroedCallAst(s->initExpr.get())) {
                    std::string badTp;
                    if (astTypeUsesUnwrappedTypeParam(s->typeAnnot, pset, badTp)) {
                        diagError(file, s->initExpr->loc, "cannot infer unconstrained type parameter '" + badTp + "' for 'zeroed()'; require a concrete zero-initializable type");
                    }
                } else if (s->kind == AstStmt::Kind::VarDecl && s->hasTypeAnnot && isBareZeroArrayCallAst(s->initExpr.get())) {
                    std::string badTp;
                    if (astTypeUsesUnwrappedTypeParam(s->typeAnnot, pset, badTp)) {
                        diagError(file, s->initExpr->loc, "cannot construct zero-initialized 'Array' with unconstrained type parameter '" + badTp + "'; provide an initializer lambda or concrete zero-initializable type");
                    }
                }
                self(self, s->initExpr.get(), nullptr);
                self(self, s->delegateExpr.get(), nullptr);
                self(self, s->target.get(), nullptr);
                self(self, s->value.get(), nullptr);
                self(self, s->cond.get(), nullptr);
                self(self, s->body.get(), nullptr);
                self(self, s->iterable.get(), nullptr);
                self(self, s->expr.get(), activeRetType);
                if (s->localFunc && s->localFunc->body) {
                    const AstTypeName* lret = s->localFunc->hasReturnType ? &s->localFunc->returnType : nullptr;
                    self(self, s->localFunc->body.get(), lret);
                }
            }
            self(self, e->tailExpr.get(), activeRetType);
            self(self, e->returnValue.get(), nullptr);
            for (const auto& te : e->templateExprs) {
                self(self, te.get(), nullptr);
            }
        };
        if (retTypeAnnot != nullptr && isBareZeroedCallAst(root)) {
            std::string badTp;
            if (astTypeUsesUnwrappedTypeParam(*retTypeAnnot, pset, badTp)) {
                diagError(file, root->loc, "cannot infer unconstrained type parameter '" + badTp + "' for 'zeroed()'; require a concrete zero-initializable type");
            }
        } else if (retTypeAnnot != nullptr && isBareZeroArrayCallAst(root)) {
            std::string badTp;
            if (astTypeUsesUnwrappedTypeParam(*retTypeAnnot, pset, badTp)) {
                diagError(file, root->loc, "cannot construct zero-initialized 'Array' with unconstrained type parameter '" + badTp + "'; provide an initializer lambda or concrete zero-initializable type");
            }
        }
        scan(scan, root, retTypeAnnot);
    };

    // 1. 直接扫描每个泛型类型模板体内的 is T / as T
    struct CallEdge {
        std::string calleeName;
        std::vector<std::string> forwardedParams;
    };
    std::unordered_map<const AstTypeDecl*, std::vector<CallEdge>> typeCallEdges;
    for (auto& kv : m_genericTypes) {
        for (auto& tmpl : kv.second) {
            const auto& decl = *tmpl.astDecl;
            tmpl.paramNeedsRuntimeType.assign(decl.typeParams.size(), false);
            std::unordered_set<std::string> pset;
            for (const auto& tp : decl.typeParams) {
                pset.insert(tp.name);
            }
            if (!tmpl.isDep) {
                for (const auto& ib : decl.initBlocks) {
                    checkTemplateZeroInit(ib.get(), pset, tmpl.sourceFile, nullptr);
                }
                for (const auto& bf : decl.bodyFields) {
                    const AstTypeName* fRet = bf.hasTypeAnnot ? &bf.typeAnnot : nullptr;
                    checkTemplateZeroInit(bf.initExpr.get(), pset, tmpl.sourceFile, fRet);
                    if (bf.getter.present) {
                        checkTemplateZeroInit(bf.getter.body.get(), pset, tmpl.sourceFile, fRet);
                    }
                    if (bf.setter.present) {
                        checkTemplateZeroInit(bf.setter.body.get(), pset, tmpl.sourceFile, nullptr);
                    }
                }
                for (const auto& sc : decl.secondaryCtors) {
                    checkTemplateZeroInit(sc.body.get(), pset, tmpl.sourceFile, nullptr);
                }
                for (const auto& m : decl.methods) {
                    std::unordered_set<std::string> mpset = pset;
                    for (const auto& mtp : m.typeParams) {
                        mpset.insert(mtp.name);
                    }
                    const AstTypeName* mRet = m.hasReturnType ? &m.returnType : nullptr;
                    checkTemplateZeroInit(m.body.get(), mpset, tmpl.sourceFile, mRet);
                }
            }
            std::unordered_set<std::string> directUsed;
            std::vector<std::pair<std::string, std::vector<std::string>>> calls;
            for (const auto& ib : decl.initBlocks) {
                scanExprRuntimeTypeParams(ib.get(), pset, directUsed, calls);
            }
            for (const auto& bf : decl.bodyFields) {
                scanExprRuntimeTypeParams(bf.initExpr.get(), pset, directUsed, calls);
                if (bf.getter.present) {
                    scanExprRuntimeTypeParams(bf.getter.body.get(), pset, directUsed, calls);
                }
                if (bf.setter.present) {
                    scanExprRuntimeTypeParams(bf.setter.body.get(), pset, directUsed, calls);
                }
            }
            for (const auto& m : decl.methods) {
                scanExprRuntimeTypeParams(m.body.get(), pset, directUsed, calls);
            }
            for (size_t i = 0; i < decl.typeParams.size(); ++i) {
                if (directUsed.count(decl.typeParams[i].name)) {
                    tmpl.paramNeedsRuntimeType[i] = true;
                }
            }
            for (auto& c : calls) {
                typeCallEdges[tmpl.astDecl].push_back(CallEdge{std::move(c.first), std::move(c.second)});
            }
        }
    }

    // 2. 直接扫描每个泛型函数与泛型扩展函数模板体内的 is T / as T
    auto scanFuncMap = [&](std::unordered_map<std::string, std::vector<GenericFuncTemplate>>& fmap, std::unordered_map<const AstFuncDecl*, std::vector<CallEdge>>& outEdges) {
        for (auto& kv : fmap) {
            for (auto& tmpl : kv.second) {
                const auto& decl = *tmpl.astDecl;
                tmpl.paramNeedsRuntimeType.assign(decl.typeParams.size(), false);
                std::unordered_set<std::string> pset;
                for (const auto& tp : decl.typeParams) {
                    pset.insert(tp.name);
                }
                if (!tmpl.isDep && decl.body != nullptr) {
                    const AstTypeName* fRet = decl.hasReturnType ? &decl.returnType : nullptr;
                    checkTemplateZeroInit(decl.body.get(), pset, tmpl.sourceFile, fRet);
                }
                std::unordered_set<std::string> directUsed;
                std::vector<std::pair<std::string, std::vector<std::string>>> calls;
                scanExprRuntimeTypeParams(decl.body.get(), pset, directUsed, calls);
                for (size_t i = 0; i < decl.typeParams.size(); ++i) {
                    if (directUsed.count(decl.typeParams[i].name)) {
                        tmpl.paramNeedsRuntimeType[i] = true;
                    }
                }
                for (auto& c : calls) {
                    outEdges[tmpl.astDecl].push_back(CallEdge{std::move(c.first), std::move(c.second)});
                }
            }
        }
    };
    std::unordered_map<const AstFuncDecl*, std::vector<CallEdge>> funcEdges;
    scanFuncMap(m_genericFuncs, funcEdges);
    scanFuncMap(m_genericExtFuncs, funcEdges);

    // 3. 沿泛型调用图不动点向上传递“需要运行期类型”标记（B3-5 第 2 条）
    auto calleeAnyNeedsRuntime = [&](const std::string& calleeName, size_t argIdx, bool explicitPos) -> bool {
        auto checkMap = [&](const std::unordered_map<std::string, std::vector<GenericFuncTemplate>>& fmap) {
            auto it = fmap.find(calleeName);
            if (it == fmap.end()) {
                return false;
            }
            for (const auto& gt : it->second) {
                if (explicitPos) {
                    if (argIdx < gt.paramNeedsRuntimeType.size() && gt.paramNeedsRuntimeType[argIdx]) {
                        return true;
                    }
                } else {
                    for (bool b : gt.paramNeedsRuntimeType) {
                        if (b) {
                            return true;
                        }
                    }
                }
            }
            return false;
        };
        if (checkMap(m_genericFuncs) || checkMap(m_genericExtFuncs)) {
            return true;
        }
        auto tit = m_genericTypes.find(calleeName);
        if (tit != m_genericTypes.end()) {
            for (const auto& gt : tit->second) {
                if (explicitPos) {
                    if (argIdx < gt.paramNeedsRuntimeType.size() && gt.paramNeedsRuntimeType[argIdx]) {
                        return true;
                    }
                } else {
                    for (bool b : gt.paramNeedsRuntimeType) {
                        if (b) {
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    };

    bool changed = true;
    while (changed) {
        changed = false;
        auto propagateForList = [&](const std::vector<AstTypeParam>& tps, std::vector<bool>& flags, const std::vector<CallEdge>& edges) {
            for (const auto& edge : edges) {
                if (!edge.forwardedParams.empty()) {
                    for (size_t ai = 0; ai < edge.forwardedParams.size(); ++ai) {
                        if (!edge.forwardedParams[ai].empty() && calleeAnyNeedsRuntime(edge.calleeName, ai, true)) {
                            for (size_t pi = 0; pi < tps.size(); ++pi) {
                                if (tps[pi].name == edge.forwardedParams[ai] && !flags[pi]) {
                                    flags[pi] = true;
                                    changed = true;
                                }
                            }
                        }
                    }
                } else if (calleeAnyNeedsRuntime(edge.calleeName, 0, false)) {
                    // 未显式写类型实参时（类型推导调用），保守地把外层类型参数标记为需要运行期类型
                    for (size_t pi = 0; pi < tps.size(); ++pi) {
                        if (!flags[pi]) {
                            flags[pi] = true;
                            changed = true;
                        }
                    }
                }
            }
        };
        for (auto& kv : m_genericFuncs) {
            for (auto& tmpl : kv.second) {
                propagateForList(tmpl.astDecl->typeParams, tmpl.paramNeedsRuntimeType, funcEdges[tmpl.astDecl]);
            }
        }
        for (auto& kv : m_genericExtFuncs) {
            for (auto& tmpl : kv.second) {
                propagateForList(tmpl.astDecl->typeParams, tmpl.paramNeedsRuntimeType, funcEdges[tmpl.astDecl]);
            }
        }
        for (auto& kv : m_genericTypes) {
            for (auto& tmpl : kv.second) {
                propagateForList(tmpl.astDecl->typeParams, tmpl.paramNeedsRuntimeType, typeCallEdges[tmpl.astDecl]);
            }
        }
    }
}

bool TypeChecker::checkNotMaterializedNullableNothing(TypeId t, const SourceLoc& loc, const std::string& file, const char* context) {
    if (t == m_types.nullableNothingType()) {
        diagError(file, loc, std::string("'Nothing?' cannot be materialized as ") + context + "; specify a concrete nullable type");
        return false;
    }
    return true;
}

bool TypeChecker::checkTypeParamConstraints(const std::vector<AstTypeParam>& tps, const std::vector<AstWhereConstraint>& wheres, const std::vector<TypeId>& args, const SourceLoc& loc, const std::string& file) {
    if (tps.size() != args.size()) {
        diagError(file, loc, "wrong number of type arguments: expected " + std::to_string(tps.size()) + ", got " + std::to_string(args.size()));
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < args.size(); ++i) {
        if (!checkNotMaterializedNullableNothing(args[i], loc, file, "a generic type argument")) {
            ok = false;
        }
    }
    if (!ok) {
        return false;
    }

    std::vector<TypeId> outerSharedBounds;
    if (m_inGenericInstantiation) {
        for (const auto& sc : m_typeParamStack) {
            for (const auto& kv : sc.bindings) {
                if (m_types.isValid(kv.second) && m_types.get(kv.second).kind == TypeKind::Interface) {
                    outerSharedBounds.push_back(kv.second);
                }
            }
        }
    }

    // 在绑定本次类型实参的临时作用域下检查所有约束（支持自引用约束如 T : Comparable<T>）
    GenericTypeArgScope scope;
    for (size_t i = 0; i < tps.size(); ++i) {
        scope.bindings[tps[i].name] = args[i];
    }
    m_typeParamStack.push_back(std::move(scope));

    auto checkOneBound = [&](const std::string& tpName, TypeId actualArg, const AstTypeName& boundAst, const SourceLoc& boundLoc) {
        if (actualArg == m_types.nothingType()) {
            // B4-3：Nothing 作为底类型满足任意泛型约束
            return;
        }
        if (boundAst.name == "AnyValue" && boundAst.typeArgs.empty() && !boundAst.isFuncType && !boundAst.isNullable) {
            if (m_types.isReference(actualArg) || actualArg == m_types.nullableNothingType()) {
                diagError(file, loc, "type argument '" + m_types.nameOf(actualArg) + "' does not satisfy 'AnyValue' constraint for type parameter '" + tpName + "'");
                ok = false;
            }
            return;
        }
        if (boundAst.name == "AnyRef" && boundAst.typeArgs.empty() && !boundAst.isFuncType) {
            if (!m_types.isReference(actualArg)) {
                diagError(file, loc, "type argument '" + m_types.nameOf(actualArg) + "' does not satisfy 'AnyRef' constraint for type parameter '" + tpName + "'");
                ok = false;
            } else if (!boundAst.isNullable && m_types.isNullable(actualArg)) {
                diagError(file, loc, "nullable type argument '" + m_types.nameOf(actualArg) + "' does not satisfy non-null 'AnyRef' constraint for type parameter '" + tpName + "'");
                ok = false;
            }
            return;
        }
        TypeId boundTid = resolveTypeName(boundAst, file);
        if (!m_types.isValid(boundTid)) {
            ok = false;
            return;
        }
        const TypeInfo& bi = m_types.get(boundTid);
        if (bi.kind != TypeKind::Interface && bi.kind != TypeKind::AnyRef) {
            diagError(file, boundLoc, "generic type bound '" + m_types.nameOf(boundTid) + "' must be 'AnyRef', 'AnyValue', or an interface");
            ok = false;
            return;
        }
        if (bi.kind == TypeKind::Interface) {
            if (m_types.isNullable(actualArg)) {
                diagError(file, loc, "nullable type argument '" + m_types.nameOf(actualArg) + "' does not implement interface '" + m_types.nameOf(boundTid) + "'");
                ok = false;
                return;
            }
            bool implements = (actualArg == boundTid);
            if (!implements) {
                const TypeInfo& ai = m_types.get(actualArg);
                for (TypeId iid : ai.implementedInterfaces) {
                    if (iid == boundTid) {
                        implements = true;
                        break;
                    }
                }
            }
            if (!implements && bi.genericBaseName == "Comparable" && bi.genericDisplayArgs.size() == 1 && bi.genericDisplayArgs[0] == actualArg &&
                (m_types.isNumeric(actualArg) || actualArg == m_types.charType() || actualArg == m_types.stringType())) {
                implements = true;
            }
            if (!implements && !outerSharedBounds.empty() && std::find(outerSharedBounds.begin(), outerSharedBounds.end(), actualArg) != outerSharedBounds.end()) {
                TypeId canonBound = m_types.canonicalOf(boundTid);
                if (actualArg == canonBound || m_types.isSubtype(actualArg, canonBound)) {
                    implements = true;
                }
            }
            if (!implements) {
                diagError(file, loc, "type argument '" + m_types.nameOf(actualArg) + "' does not satisfy constraint '" + m_types.nameOf(boundTid) + "' for type parameter '" + tpName + "'");
                ok = false;
            }
        }
    };

    for (size_t i = 0; i < tps.size(); ++i) {
        if (tps[i].hasUpperBound) {
            checkOneBound(tps[i].name, args[i], tps[i].upperBound, tps[i].loc);
        }
    }
    for (const auto& wc : wheres) {
        bool found = false;
        for (size_t i = 0; i < tps.size(); ++i) {
            if (tps[i].name == wc.paramName) {
                found = true;
                checkOneBound(wc.paramName, args[i], wc.bound, wc.loc);
                break;
            }
        }
        if (!found) {
            diagError(file, wc.loc, "unknown type parameter '" + wc.paramName + "' in 'where' clause");
            ok = false;
        }
    }

    m_typeParamStack.pop_back();
    return ok;
}

TypeId TypeChecker::resolveSharedRefTypeParamBinding(const std::string& tpName, const std::vector<AstTypeParam>& tps, const std::vector<AstWhereConstraint>& wheres, const std::string& file) {
    std::vector<TypeId> bounds;
    auto addBound = [&](const AstTypeName& boundAst) {
        if ((boundAst.name == "AnyRef" || boundAst.name == "AnyValue") && boundAst.typeArgs.empty() && !boundAst.isFuncType) {
            return;
        }
        TypeId btid = resolveTypeName(boundAst, file);
        if (m_types.isValid(btid) && m_types.get(btid).kind == TypeKind::Interface) {
            for (TypeId existing : bounds) {
                if (existing == btid) {
                    return;
                }
            }
            bounds.push_back(btid);
        }
    };
    for (const auto& tp : tps) {
        if (tp.name == tpName && tp.hasUpperBound) {
            addBound(tp.upperBound);
        }
    }
    for (const auto& wc : wheres) {
        if (wc.paramName == tpName) {
            addBound(wc.bound);
        }
    }
    if (bounds.empty()) {
        return m_types.anyRefType();
    }
    if (bounds.size() == 1) {
        return bounds[0];
    }
    std::vector<TypeId> sorted = bounds;
    std::sort(sorted.begin(), sorted.end());
    std::string key = "$Bound<";
    std::string mkey = "$Bound";
    for (size_t i = 0; i < sorted.size(); ++i) {
        if (i > 0) {
            key += "&";
        }
        key += std::to_string(sorted[i]);
        mkey += "_" + std::to_string(sorted[i]);
    }
    key += ">";
    if (auto it = m_boundInterfaceCache.find(key); it != m_boundInterfaceCache.end()) {
        return it->second;
    }
    TypeId btid = m_types.reserveInterface(key, mkey, false, false, false);
    m_types.markIntersectionBound(btid);
    InterfaceMeta im;
    im.typeId = btid;
    im.sourceFile = file;
    im.resolved = true;
    im.directSupers = bounds;
    auto addAllSup = [&](TypeId sid) {
        for (TypeId existing : im.allSupers) {
            if (existing == sid) {
                return;
            }
        }
        im.allSupers.push_back(sid);
    };
    for (TypeId b : bounds) {
        addAllSup(b);
        auto bit = m_interfaces.find(b);
        if (bit != m_interfaces.end()) {
            for (TypeId ss : bit->second.allSupers) {
                addAllSup(ss);
            }
        }
    }
    m_types.setTypeInterfaces(btid, im.allSupers);
    m_interfaces.emplace(btid, std::move(im));
    m_boundInterfaceCache.emplace(key, btid);
    return btid;
}

TypeId TypeChecker::resolveGenericTypeAlias(const std::string& name, const std::vector<AstTypeName>& rawTypeArgs, const SourceLoc& useLoc, const std::string& file) {
    TypeAliasInfo* tai = lookupTypeAliasInfo(name, file);
    if (tai == nullptr || tai->decl == nullptr) {
        return INVALID_TYPE_ID;
    }
    auto& info = *tai;
    const auto& decl = *info.decl;
    checkPrivateDepLeak(info.ownerModule, decl.name, useLoc, file);
    if (decl.typeParams.size() != rawTypeArgs.size()) {
        diagError(file, useLoc, "typealias '" + name + "' expects " + std::to_string(decl.typeParams.size()) + " type argument(s), got " + std::to_string(rawTypeArgs.size()));
        return INVALID_TYPE_ID;
    }
    if (info.resolving) {
        diagError(file, useLoc, "cyclic typealias definition involving '" + name + "'");
        return INVALID_TYPE_ID;
    }
    std::vector<TypeId> resolvedArgs;
    resolvedArgs.reserve(rawTypeArgs.size());
    for (const auto& ta : rawTypeArgs) {
        TypeId tid = resolveTypeName(ta, file);
        if (!m_types.isValid(tid)) {
            return INVALID_TYPE_ID;
        }
        if (!checkNotMaterializedNullableNothing(tid, ta.loc, file, "a typealias argument")) {
            return INVALID_TYPE_ID;
        }
        resolvedArgs.push_back(tid);
    }
    info.resolving = true;
    GenericTypeArgScope scope;
    for (size_t i = 0; i < decl.typeParams.size(); ++i) {
        scope.bindings[decl.typeParams[i].name] = resolvedArgs[i];
    }
    m_typeParamStack.push_back(std::move(scope));
    TypeId target = resolveTypeName(decl.targetType, info.sourceFile);
    m_typeParamStack.pop_back();
    info.resolving = false;
    return target;
}

TypeId TypeChecker::instantiateGenericType(const std::string& baseName, const std::vector<TypeId>& rawArgs, const SourceLoc& loc, const std::string& file) {
    const GenericTypeTemplate* tmplPtr = lookupGenericTypeTemplate(baseName, file);
    if (tmplPtr == nullptr || tmplPtr->astDecl == nullptr) {
        return INVALID_TYPE_ID;
    }
    const GenericTypeTemplate& tmpl = *tmplPtr;
    const AstTypeDecl& decl = *tmpl.astDecl;
    const std::string& realName = tmpl.name;
    checkPrivateDepLeak(tmpl.ownerModule, realName, loc, file);
    if (tmpl.isDep && tmpl.ownerModule != m_moduleName) {
        std::string ns = tmpl.ownerNamespace.empty() ? tmpl.ownerModule : tmpl.ownerNamespace;
        recordImportedBodyContract(tmpl.ownerModule, "gtype:" + ns + "::" + realName, decl.bodyTokenHash);
    }
    if (!checkTypeParamConstraints(decl.typeParams, decl.whereConstraints, rawArgs, loc, file)) {
        return INVALID_TYPE_ID;
    }

    std::string manglePrefix = tmpl.ownerNamespace.empty() ? realName : (tmpl.ownerNamespace + "." + realName);
    if (decl.visibility == AstVisibility::Private) {
        manglePrefix += "$f" + std::to_string(tmpl.ownerFileId);
    }

    auto buildKey = [&](const std::vector<TypeId>& args) {
        std::string k = manglePrefix + "<";
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) {
                k += ",";
            }
            k += std::to_string(args[i]);
        }
        k += ">";
        return k;
    };

    std::string displayKey = buildKey(rawArgs);
    if (auto cit = m_genericTypeInstCache.find(displayKey); cit != m_genericTypeInstCache.end()) {
        return cit->second;
    }

    // B3-5 实参规范化：引用实参且不需要运行期类型时共享 AnyRef，值实参与需要运行期类型的引用实参特化
    // 注：泛型 interface 仍按规范化实参构造（实现类共享/特化与接口保持一致）
    std::vector<TypeId> canonArgs(rawArgs.size(), INVALID_TYPE_ID);
    std::vector<bool> argIsShared(rawArgs.size(), false);
    bool anyShared = false;
    bool hasValueOrSpecializedArg = false;
    for (size_t i = 0; i < rawArgs.size(); ++i) {
        bool needsRt = (i < tmpl.paramNeedsRuntimeType.size()) && tmpl.paramNeedsRuntimeType[i];
        // struct / enum 是值类型，若某个类型参数用于结构体字段且是引用类型，也可按 AnyRef (8B pointer) 共享
        if (m_types.isReference(rawArgs[i]) && !needsRt) {
            canonArgs[i] = m_types.anyRefType();
            argIsShared[i] = true;
            if (rawArgs[i] != m_types.anyRefType()) {
                anyShared = true;
            }
        } else {
            canonArgs[i] = rawArgs[i];
            argIsShared[i] = false;
            hasValueOrSpecializedArg = true;
        }
    }
    const bool canonIsExternalShared = tmpl.isDep && !tmpl.ownerModule.empty() && tmpl.ownerModule != m_moduleName && !hasValueOrSpecializedArg && canPreMaterializeSharedGeneric(tmpl);

    auto formatDisplayName = [&](const std::vector<TypeId>& args) {
        std::string s = realName + "<";
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) {
                s += ", ";
            }
            s += m_types.nameOf(args[i]);
        }
        s += ">";
        return s;
    };
    auto formatRuntimeName = [&]() {
        std::string s = realName + "<";
        for (size_t i = 0; i < canonArgs.size(); ++i) {
            if (i > 0) {
                s += ", ";
            }
            s += argIsShared[i] ? "*" : m_types.nameOf(canonArgs[i]);
        }
        s += ">";
        return s;
    };
    auto formatMangleName = [&](const std::vector<TypeId>& args) {
        std::string s = manglePrefix + "$";
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) {
                s += "_";
            }
            s += m_types.get(args[i]).mangleName;
        }
        return s;
    };

    // 1. 先实例化或命中物理规范类型 canonTid
    std::string canonKey = buildKey(canonArgs);
    TypeId canonTid = INVALID_TYPE_ID;
    if (auto cit = m_genericTypeInstCache.find(canonKey); cit != m_genericTypeInstCache.end()) {
        canonTid = cit->second;
    } else {
        std::string canonDisplay = formatDisplayName(canonArgs);
        std::string canonRuntime = formatRuntimeName();
        std::string canonMangle = formatMangleName(canonArgs);

        if (decl.kind == AstTypeDeclKind::Interface) {
            canonTid = m_types.reserveInterface(canonDisplay, canonMangle, decl.isSealed, decl.isFunInterface, false);
            InterfaceMeta im;
            im.typeId = canonTid;
            im.astDecl = &decl;
            im.sourceFile = tmpl.sourceFile;
            im.visibility = decl.visibility;
            im.isPublishedApi = tmpl.isPublishedApi;
            im.isSealed = decl.isSealed;
            im.isFunInterface = decl.isFunInterface;
            im.ownerModule = tmpl.ownerModule;
            im.ownerNamespace = tmpl.ownerNamespace;
            im.ownerFileId = tmpl.ownerFileId;
            im.isDep = canonIsExternalShared;
            m_interfaces.emplace(canonTid, std::move(im));
            m_ifaceOrder.push_back(canonTid);
        } else {
            if (decl.kind == AstTypeDeclKind::Struct) {
                uint32_t expAlign = parseAlignAnnotation(decl.annotations, tmpl.sourceFile);
                canonTid = m_types.reserveStruct(canonDisplay, decl.isData, expAlign, canonMangle);
            } else if (decl.kind == AstTypeDeclKind::Enum) {
                bool isPayload = false;
                for (const auto& ev : decl.enumVariants) {
                    if (ev.hasParens && !ev.params.empty()) {
                        isPayload = true;
                        break;
                    }
                }
                canonTid = m_types.reserveEnum(canonDisplay, canonMangle, isPayload, false);
            } else {
                canonTid = m_types.reserveClass(canonDisplay, canonMangle, decl.isData, false, false, false, false);
            }
            StructMeta meta;
            meta.typeId = canonTid;
            meta.astDecl = &decl;
            meta.sourceFile = tmpl.sourceFile;
            meta.declKind = decl.kind;
            meta.visibility = decl.visibility;
            meta.isPublishedApi = tmpl.isPublishedApi;
            meta.isData = decl.isData;
            meta.hasPrimaryCtor = decl.hasPrimaryCtor;
            meta.isEnum = (decl.kind == AstTypeDeclKind::Enum);
            meta.ownerModule = tmpl.ownerModule;
            meta.ownerNamespace = tmpl.ownerNamespace;
            meta.ownerFileId = tmpl.ownerFileId;
            meta.isDep = canonIsExternalShared;
            for (size_t i = 0; i < decl.typeParams.size(); ++i) {
                meta.typeParamBindings[decl.typeParams[i].name] = canonArgs[i];
            }
            m_structs.emplace(canonTid, std::move(meta));
            m_typeOrder.push_back(canonTid);
        }

        m_types.setGenericMetadata(canonTid, realName, canonRuntime, canonArgs, argIsShared);
        if (realName == "Array" && tmpl.ownerModule == "std" && canonArgs.size() == 1u) {
            m_types.setBuiltinArrayElem(canonTid, canonArgs[0]);
        }
        // 立刻写入缓存，防止自引用（如 class Node<T>(val next: Node<T>?)）无限递归
        m_genericTypeInstCache[canonKey] = canonTid;

        GenericTypeArgScope scope;
        for (size_t i = 0; i < decl.typeParams.size(); ++i) {
            scope.bindings[decl.typeParams[i].name] = canonArgs[i];
        }
        m_typeParamStack.push_back(scope);
        // 若共享引用类型参数带有接口约束（如 T : Comparable<T> 或 where 多接口约束），在规范类型体内将 T 绑定到对应接口/交集接口，使其字段、运算符与方法天然支持接口分派
        if (decl.kind != AstTypeDeclKind::Interface) {
            for (size_t i = 0; i < decl.typeParams.size(); ++i) {
                if (argIsShared[i]) {
                    TypeId boundTid = resolveSharedRefTypeParamBinding(decl.typeParams[i].name, decl.typeParams, decl.whereConstraints, tmpl.sourceFile);
                    m_typeParamStack.back().bindings[decl.typeParams[i].name] = boundTid;
                    scope.bindings[decl.typeParams[i].name] = boundTid;
                    m_structs[canonTid].typeParamBindings[decl.typeParams[i].name] = boundTid;
                }
            }
        }

        if (m_hirMod != nullptr) {
            resolveSupertypesAndCheckInterfaces(*m_hirMod);
            if (decl.kind != AstTypeDeclKind::Interface) {
                registerTypeMembers(canonTid, *m_hirMod);
                synthesizeTypeSpecialMembers(m_structs[canonTid], *m_hirMod);
                resolveOneTypeDelegatedProperties(canonTid, true, *m_hirMod);
                if (!canonIsExternalShared) {
                    validateTypeInterfaceOverrides(m_structs[canonTid], *m_hirMod);
                    m_pendingGenericTypeBodies.push_back(PendingGenericTypeBody{canonTid, scope.bindings});
                } else {
                    auto& cmeta = m_structs[canonTid];
                    for (TypeId iid : m_types.get(canonTid).implementedInterfaces) {
                        const auto& iim = m_interfaces[iid];
                        for (const auto& sl : iim.slots) {
                            if (!sl.hasDefault || sl.defaultFuncId == INVALID_LIR_ID) {
                                continue;
                            }
                            if (sl.kind == InterfaceSlotSpec::Kind::Method) {
                                auto& ovs = cmeta.methodOverloads[sl.name];
                                bool exists = false;
                                for (uint32_t efid : ovs) {
                                    if (m_funcSigs[efid].paramTypes.size() == 1u + sl.paramTypes.size()) {
                                        exists = true;
                                        break;
                                    }
                                }
                                if (!exists) {
                                    ovs.push_back(sl.defaultFuncId);
                                }
                            } else if (sl.kind == InterfaceSlotSpec::Kind::PropGet && cmeta.props.find(sl.name) == cmeta.props.end()) {
                                uint32_t setFn = INVALID_LIR_ID;
                                for (const auto& sl2 : iim.slots) {
                                    if (sl2.kind == InterfaceSlotSpec::Kind::PropSet && sl2.name == sl.name && sl2.hasDefault) {
                                        setFn = sl2.defaultFuncId;
                                        break;
                                    }
                                }
                                PropMeta pm;
                                pm.name = sl.name;
                                pm.loc = decl.loc;
                                pm.visibility = AstVisibility::Public;
                                pm.setterVisibility = AstVisibility::Public;
                                pm.isVal = (setFn == INVALID_LIR_ID);
                                pm.hasBackingField = false;
                                pm.type = sl.returnType;
                                pm.hasCustomGetter = true;
                                pm.hasCustomSetter = !pm.isVal;
                                pm.getterFuncId = sl.defaultFuncId;
                                pm.setterFuncId = setFn;
                                cmeta.props.emplace(sl.name, std::move(pm));
                                cmeta.propOrder.push_back(sl.name);
                            }
                        }
                    }
                }
            }
        }
        m_typeParamStack.pop_back();
    }

    if (!anyShared) {
        m_genericTypeInstCache[displayKey] = canonTid;
        return canonTid;
    }

    // 2. 存在被共享的引用类型实参：创建逻辑视图类型（共享 canonTid 的物理布局、YkTypeDesc、TypeId 和方法代码）
    std::string viewDisplay = formatDisplayName(rawArgs);
    TypeId viewTid = m_types.createSharedGenericView(canonTid, viewDisplay, realName, rawArgs, argIsShared);
    m_genericTypeInstCache[displayKey] = viewTid;

    GenericTypeArgScope viewScope;
    for (size_t i = 0; i < decl.typeParams.size(); ++i) {
        viewScope.bindings[decl.typeParams[i].name] = rawArgs[i];
    }
    m_typeParamStack.push_back(viewScope);

    if (decl.kind == AstTypeDeclKind::Interface) {
        InterfaceMeta vim = m_interfaces[canonTid];
        vim.typeId = viewTid;
        // 同步视图上的父接口（按逻辑类型实参解析，供 is/as 推导与子类型检查使用）
        vim.directSupers.clear();
        vim.allSupers.clear();
        std::vector<TypeId> implIfaces;
        for (const auto& supTn : decl.superInterfaces) {
            TypeId supId = resolveTypeName(supTn, tmpl.sourceFile);
            if (m_types.isValid(supId) && m_types.get(supId).kind == TypeKind::Interface) {
                vim.directSupers.push_back(supId);
                vim.allSupers.push_back(supId);
                implIfaces.push_back(supId);
                for (TypeId ss : m_interfaces[supId].allSupers) {
                    vim.allSupers.push_back(ss);
                    implIfaces.push_back(ss);
                }
            }
        }
        // 更新逻辑属性类型、逻辑方法签名以及对应的虚分派槽位（含从泛型父接口继承的槽位）
        for (const auto& bf : decl.bodyFields) {
            if (bf.hasTypeAnnot) {
                auto pit = vim.abstractProps.find(bf.name);
                if (pit != vim.abstractProps.end()) {
                    TypeId lpt = resolveTypeName(bf.typeAnnot, tmpl.sourceFile);
                    pit->second.type = lpt;
                    if (pit->second.slotIdxGet < vim.slots.size()) {
                        vim.slots[pit->second.slotIdxGet].returnType = lpt;
                    }
                    if (!pit->second.isVal && pit->second.slotIdxSet < vim.slots.size()) {
                        vim.slots[pit->second.slotIdxSet].paramTypes = {lpt};
                    }
                }
            }
        }
        for (size_t mi = 0; mi < decl.methods.size() && mi < vim.abstractMethods.size(); ++mi) {
            const auto& m = decl.methods[mi];
            auto& ms = vim.abstractMethods[mi];
            ms.paramTypes.clear();
            for (const auto& p : m.params) {
                ms.paramTypes.push_back(resolveTypeName(p.type, tmpl.sourceFile));
            }
            if (m.hasReturnType) {
                ms.returnType = resolveTypeName(m.returnType, tmpl.sourceFile);
            }
            if (ms.slotIdx < vim.slots.size()) {
                vim.slots[ms.slotIdx].paramTypes = ms.paramTypes;
                vim.slots[ms.slotIdx].returnType = ms.returnType;
            }
        }
        for (size_t si = 0; si < vim.slots.size(); ++si) {
            auto& sl = vim.slots[si];
            if (m_types.canonicalOf(sl.declaringInterface) == canonTid) {
                continue;
            }
            for (TypeId supViewId : vim.allSupers) {
                if (m_types.canonicalOf(supViewId) == m_types.canonicalOf(sl.declaringInterface)) {
                    const auto& supIm = m_interfaces[supViewId];
                    for (const auto& supSl : supIm.slots) {
                        if (supSl.kind == sl.kind && supSl.name == sl.name && m_types.canonicalOf(supSl.declaringInterface) == m_types.canonicalOf(sl.declaringInterface) && supSl.paramTypes.size() == sl.paramTypes.size()) {
                            sl.paramTypes = supSl.paramTypes;
                            sl.returnType = supSl.returnType;
                            break;
                        }
                    }
                    break;
                }
            }
        }
        m_types.setTypeInterfaces(viewTid, std::move(implIfaces));
        m_interfaces.emplace(viewTid, std::move(vim));
    } else {
        StructMeta vmeta = m_structs[canonTid];
        vmeta.typeId = viewTid;
        vmeta.typeParamBindings = viewScope.bindings;

        // 解析视图逻辑父接口列表（使 ArrayList<Foo> 成为 List<Foo> 的子类型！）
        std::vector<TypeId> viewIfaces;
        auto addU = [&](TypeId x) {
            for (TypeId e : viewIfaces) {
                if (e == x) {
                    return;
                }
            }
            viewIfaces.push_back(x);
        };
        for (const auto& supTn : decl.superInterfaces) {
            TypeId supId = resolveTypeName(supTn, tmpl.sourceFile);
            if (m_types.isValid(supId) && m_types.get(supId).kind == TypeKind::Interface) {
                addU(supId);
                for (TypeId ss : m_interfaces[supId].allSupers) {
                    addU(ss);
                }
            }
        }
        m_types.setTypeInterfaces(viewTid, std::move(viewIfaces));

        // 记录主构造字段与成员属性的逻辑类型
        for (const auto& pp : decl.primaryParams) {
            if (pp.hasValVar) {
                vmeta.logicalFieldTypes[pp.name] = resolveTypeName(pp.type, tmpl.sourceFile);
            }
        }
        for (const auto& bf : decl.bodyFields) {
            if (bf.hasTypeAnnot) {
                vmeta.logicalFieldTypes[bf.name] = resolveTypeName(bf.typeAnnot, tmpl.sourceFile);
            }
        }
        // 记录枚举变体的逻辑字段类型
        if (decl.kind == AstTypeDeclKind::Enum) {
            for (size_t vi = 0; vi < decl.enumVariants.size(); ++vi) {
                std::vector<TypeId> fts;
                for (const auto& p : decl.enumVariants[vi].params) {
                    fts.push_back(resolveTypeName(p.type, tmpl.sourceFile));
                }
                vmeta.logicalEnumVariantFieldTypes[static_cast<uint32_t>(vi)] = std::move(fts);
            }
        }
        // 记录成员方法的逻辑参数与返回类型
        for (const auto& kv : vmeta.methodOverloads) {
            for (uint32_t fid : kv.second) {
                const auto& sig = m_funcSigs[fid];
                if (sig.astDecl != nullptr) {
                    std::vector<TypeId> lps;
                    lps.push_back(viewTid);
                    for (const auto& p : sig.astDecl->params) {
                        lps.push_back(resolveTypeName(p.type, tmpl.sourceFile));
                    }
                    vmeta.logicalMethodParamTypes[fid] = std::move(lps);
                    if (sig.astDecl->hasReturnType) {
                        vmeta.logicalMethodRetTypes[fid] = resolveTypeName(sig.astDecl->returnType, tmpl.sourceFile);
                    }
                }
            }
        }
        // 主构造器逻辑参数类型及 data 类型合成的 component1..N 逻辑返回类型
        if (vmeta.primaryCtorFuncId != INVALID_LIR_ID) {
            std::vector<TypeId> lps;
            for (const auto& p : decl.primaryParams) {
                lps.push_back(resolveTypeName(p.type, tmpl.sourceFile));
            }
            vmeta.logicalMethodParamTypes[vmeta.primaryCtorFuncId] = lps;
            vmeta.logicalMethodRetTypes[vmeta.primaryCtorFuncId] = viewTid;
            if (vmeta.isData) {
                for (size_t ci = 0; ci < lps.size(); ++ci) {
                    auto compIt = vmeta.methodOverloads.find("component" + std::to_string(ci + 1));
                    if (compIt != vmeta.methodOverloads.end()) {
                        for (uint32_t cfid : compIt->second) {
                            if (m_funcSigs[cfid].paramTypes.size() == 1u) {
                                vmeta.logicalMethodRetTypes[cfid] = lps[ci];
                            }
                        }
                    }
                }
            }
        }
        m_structs.emplace(viewTid, std::move(vmeta));
    }

    m_typeParamStack.pop_back();
    return viewTid;
}

void TypeChecker::drainPendingGenericInstantiations(HirModule& mod) {
    bool savedInGen = m_inGenericInstantiation;
    m_inGenericInstantiation = true;
    while (!m_pendingGenericTypeBodies.empty() || !m_pendingGenericFuncBodies.empty()) {
        while (!m_pendingGenericTypeBodies.empty()) {
            PendingGenericTypeBody item = std::move(m_pendingGenericTypeBodies.back());
            m_pendingGenericTypeBodies.pop_back();
            m_typeParamStack.push_back(GenericTypeArgScope{item.typeParamBindings});
            auto sit = m_structs.find(item.typeId);
            if (sit != m_structs.end()) {
                auto& meta = sit->second;
                std::string savedFile = m_currentFile;
                m_currentFile = meta.sourceFile;
                checkPropertyAccessors(meta, mod);
                if (meta.primaryCtorFuncId != INVALID_LIR_ID) {
                    checkTypePrimaryCtor(meta, mod);
                }
                for (size_t si = 0; si < meta.secondaryCtorFuncIds.size(); ++si) {
                    checkTypeSecondaryCtor(meta, si, meta.secondaryCtorFuncIds[si], mod);
                }
                for (const auto& kv : meta.methodOverloads) {
                    for (uint32_t mid : kv.second) {
                        if (mid < m_funcChecked.size() && !m_funcChecked[mid] && m_funcSigs[mid].astDecl != nullptr) {
                            checkFunction(mid, mod);
                        }
                    }
                }
                m_currentFile = savedFile;
            }
            m_typeParamStack.pop_back();
        }
        while (!m_pendingGenericFuncBodies.empty()) {
            PendingGenericFuncBody item = std::move(m_pendingGenericFuncBodies.back());
            m_pendingGenericFuncBodies.pop_back();
            if (item.funcId < m_funcChecked.size() && !m_funcChecked[item.funcId]) {
                std::string savedFile = m_currentFile;
                m_currentFile = m_funcSigs[item.funcId].sourceFile;
                m_typeParamStack.push_back(GenericTypeArgScope{item.typeParamBindings});
                checkFunction(item.funcId, mod);
                m_typeParamStack.pop_back();
                m_currentFile = savedFile;
            }
        }
    }
    m_inGenericInstantiation = savedInGen;
}

void TypeChecker::unifyTypeName(const AstTypeName& pattern, TypeId concrete, const std::unordered_set<std::string>& paramSet, std::unordered_map<std::string, TypeId>& inferred) {
    if (!m_types.isValid(concrete) || concrete == m_types.nothingType()) {
        return;
    }
    if (pattern.isFuncType) {
        TypeId base = m_types.unwrapNullable(concrete);
        const TypeInfo& ci = m_types.get(base);
        if (ci.kind != TypeKind::Function) {
            return;
        }
        size_t offset = 0;
        if (pattern.isReceiverFuncType && pattern.receiverType && !ci.funcParamTypes.empty()) {
            unifyTypeName(*pattern.receiverType, ci.funcParamTypes[0], paramSet, inferred);
            offset = 1;
        }
        for (size_t i = 0; i < pattern.funcParamTypes.size() && (offset + i) < ci.funcParamTypes.size(); ++i) {
            unifyTypeName(pattern.funcParamTypes[i], ci.funcParamTypes[offset + i], paramSet, inferred);
        }
        if (pattern.funcReturnType) {
            unifyTypeName(*pattern.funcReturnType, ci.funcReturnType, paramSet, inferred);
        }
        return;
    }
    // 直接类型参数 T 或 T?
    if (pattern.typeArgs.empty() && paramSet.count(pattern.name)) {
        TypeId candidate = pattern.isNullable ? m_types.unwrapNullable(concrete) : concrete;
        if (candidate == m_types.nullableNothingType()) {
            return;
        }
        auto it = inferred.find(pattern.name);
        if (it == inferred.end()) {
            inferred[pattern.name] = candidate;
        } else if (it->second != candidate) {
            TypeId common = commonBranchType(it->second, candidate);
            if (m_types.isValid(common) && common != m_types.nullableNothingType()) {
                it->second = common;
            }
        }
        return;
    }
    // 泛型容器类型 G<T1, T2>（支持沿父接口向上匹配，例如传 ArrayList<Int> 给 List<T>）
    if (!pattern.typeArgs.empty()) {
        TypeId base = m_types.unwrapNullable(concrete);
        const TypeInfo& ci = m_types.get(base);
        if (pattern.name == "InlineArray" && ci.kind == TypeKind::InlineArray && pattern.typeArgs.size() == 1) {
            unifyTypeName(pattern.typeArgs[0], ci.elemType, paramSet, inferred);
            return;
        }
        if (pattern.name == "RawArray" && ci.kind == TypeKind::RawArray && pattern.typeArgs.size() == 1) {
            unifyTypeName(pattern.typeArgs[0], ci.elemType, paramSet, inferred);
            return;
        }
        auto tryMatchGenericInfo = [&](const TypeInfo& ti) -> bool {
            bool nameMatches = (ti.genericBaseName == pattern.name);
            if (!nameMatches) {
                const auto* pgt = lookupGenericTypeTemplate(pattern.name);
                if (pgt != nullptr && pgt->name == ti.genericBaseName) {
                    nameMatches = true;
                }
            }
            if (nameMatches && ti.genericDisplayArgs.size() == pattern.typeArgs.size()) {
                for (size_t i = 0; i < pattern.typeArgs.size(); ++i) {
                    unifyTypeName(pattern.typeArgs[i], ti.genericDisplayArgs[i], paramSet, inferred);
                }
                return true;
            }
            return false;
        };
        if (tryMatchGenericInfo(ci)) {
            return;
        }
        for (TypeId iid : ci.implementedInterfaces) {
            if (tryMatchGenericInfo(m_types.get(iid))) {
                return;
            }
        }
    }
}

bool TypeChecker::tryInferGenericArgs(const std::vector<AstTypeParam>& tps, const AstTypeName* receiverAst, TypeId actualRecvType, const std::vector<AstParam>& params, const std::vector<TypeId>& argTypes, const AstTypeName* retAst,
                                      TypeId expectedRetType, const std::vector<TypeId>& explicitArgs, std::vector<TypeId>& outArgs) {
    outArgs.assign(tps.size(), INVALID_TYPE_ID);
    if (!explicitArgs.empty()) {
        if (explicitArgs.size() != tps.size()) {
            return false;
        }
        outArgs = explicitArgs;
        return true;
    }
    std::unordered_set<std::string> paramSet;
    for (const auto& tp : tps) {
        paramSet.insert(tp.name);
    }
    std::unordered_map<std::string, TypeId> inferred;
    if (receiverAst != nullptr && m_types.isValid(actualRecvType)) {
        unifyTypeName(*receiverAst, actualRecvType, paramSet, inferred);
    }
    for (size_t i = 0; i < params.size() && i < argTypes.size(); ++i) {
        if (m_types.isValid(argTypes[i])) {
            unifyTypeName(params[i].type, argTypes[i], paramSet, inferred);
        }
    }
    if (retAst != nullptr && m_types.isValid(expectedRetType)) {
        unifyTypeName(*retAst, expectedRetType, paramSet, inferred);
    }
    for (size_t i = 0; i < tps.size(); ++i) {
        auto it = inferred.find(tps[i].name);
        if (it == inferred.end() || !m_types.isValid(it->second)) {
            return false;
        }
        outArgs[i] = it->second;
    }
    return true;
}

uint32_t TypeChecker::instantiateGenericFunc(const GenericFuncTemplate& tmpl, size_t tmplId, const std::vector<TypeId>& rawArgs, const SourceLoc& loc, bool& outUsedSharing, TypeId& outLogicalRetType,
                                             std::vector<TypeId>& outLogicalParamTypes) {
    outUsedSharing = false;
    outLogicalRetType = INVALID_TYPE_ID;
    outLogicalParamTypes.clear();
    const AstFuncDecl& f = *tmpl.astDecl;
    checkPrivateDepLeak(tmpl.ownerModule, tmpl.name, loc, m_currentFile);
    if (tmpl.isDep && tmpl.ownerModule != m_moduleName) {
        std::string ns = tmpl.ownerNamespace.empty() ? tmpl.ownerModule : tmpl.ownerNamespace;
        std::string bkey = formatGenericFuncContractKey(ns, tmpl.name, f);
        recordImportedBodyContract(tmpl.ownerModule, bkey, f.bodyTokenHash);
    }
    if (!checkTypeParamConstraints(f.typeParams, f.whereConstraints, rawArgs, loc, tmpl.sourceFile)) {
        return INVALID_LIR_ID;
    }

    // 计算调用点精确逻辑签名（rawArgs）
    {
        GenericTypeArgScope rawScope;
        for (size_t i = 0; i < f.typeParams.size(); ++i) {
            rawScope.bindings[f.typeParams[i].name] = rawArgs[i];
        }
        m_typeParamStack.push_back(std::move(rawScope));
        if (f.hasReceiver) {
            outLogicalParamTypes.push_back(resolveTypeName(f.receiverType, tmpl.sourceFile));
        }
        for (const auto& p : f.params) {
            outLogicalParamTypes.push_back(resolveTypeName(p.type, tmpl.sourceFile));
        }
        if (f.hasReturnType) {
            outLogicalRetType = resolveTypeName(f.returnType, tmpl.sourceFile);
        } else if (!f.isExprBody) {
            outLogicalRetType = m_types.unitType();
        }
        m_typeParamStack.pop_back();
    }

    // B3-5 规范化：inline 泛型函数按具体实参特化；非 inline 泛型函数对不需要运行期类型的引用实参共享 AnyRef
    std::vector<TypeId> canonArgs(rawArgs.size(), INVALID_TYPE_ID);
    for (size_t i = 0; i < rawArgs.size(); ++i) {
        bool needsRt = f.isInline || (i < tmpl.paramNeedsRuntimeType.size() && tmpl.paramNeedsRuntimeType[i]);
        if (m_types.isReference(rawArgs[i]) && !needsRt) {
            canonArgs[i] = m_types.anyRefType();
            if (rawArgs[i] != m_types.anyRefType()) {
                outUsedSharing = true;
            }
        } else {
            canonArgs[i] = rawArgs[i];
        }
    }

    (void)tmplId;
    std::string cacheKey = std::to_string(reinterpret_cast<uintptr_t>(tmpl.astDecl)) + "<";
    for (size_t i = 0; i < canonArgs.size(); ++i) {
        if (i > 0) {
            cacheKey += ",";
        }
        cacheKey += std::to_string(canonArgs[i]);
    }
    cacheKey += ">";
    if (auto cit = m_genericFuncInstCache.find(cacheKey); cit != m_genericFuncInstCache.end()) {
        uint32_t fid = cit->second;
        if (!m_types.isValid(outLogicalRetType)) {
            // 表达式体函数尚未写返回类型时，先检查物理函数体以取得返回类型
            if (!m_funcChecked[fid]) {
                GenericTypeArgScope cs;
                for (size_t i = 0; i < f.typeParams.size(); ++i) {
                    cs.bindings[f.typeParams[i].name] = canonArgs[i];
                }
                bool savedInGen = m_inGenericInstantiation;
                m_inGenericInstantiation = true;
                m_typeParamStack.push_back(cs);
                for (size_t i = 0; i < f.typeParams.size(); ++i) {
                    bool needsRt = f.isInline || (i < tmpl.paramNeedsRuntimeType.size() && tmpl.paramNeedsRuntimeType[i]);
                    if (m_types.isReference(rawArgs[i]) && !needsRt) {
                        m_typeParamStack.back().bindings[f.typeParams[i].name] = resolveSharedRefTypeParamBinding(f.typeParams[i].name, f.typeParams, f.whereConstraints, tmpl.sourceFile);
                    }
                }
                checkFunction(fid, *m_hirMod);
                m_typeParamStack.pop_back();
                m_inGenericInstantiation = savedInGen;
            }
            outLogicalRetType = m_funcSigs[fid].returnType;
        }
        return fid;
    }

    // 创建新的实例化函数签名与 HirFunction
    GenericTypeArgScope canonScope;
    for (size_t i = 0; i < f.typeParams.size(); ++i) {
        canonScope.bindings[f.typeParams[i].name] = canonArgs[i];
    }
    m_typeParamStack.push_back(canonScope);
    for (size_t i = 0; i < f.typeParams.size(); ++i) {
        bool needsRt = f.isInline || (i < tmpl.paramNeedsRuntimeType.size() && tmpl.paramNeedsRuntimeType[i]);
        if (m_types.isReference(rawArgs[i]) && !needsRt) {
            TypeId boundTid = resolveSharedRefTypeParamBinding(f.typeParams[i].name, f.typeParams, f.whereConstraints, tmpl.sourceFile);
            m_typeParamStack.back().bindings[f.typeParams[i].name] = boundTid;
            canonScope.bindings[f.typeParams[i].name] = boundTid;
        }
    }

    std::string instName = f.name + "$";
    for (size_t i = 0; i < canonArgs.size(); ++i) {
        if (i > 0) {
            instName += "_";
        }
        instName += m_types.get(canonArgs[i]).mangleName;
    }

    FuncSig sig;
    sig.name = instName;
    sig.sourceFile = tmpl.sourceFile;
    sig.visibility = f.visibility;
    sig.isOperator = f.isOperator;
    sig.isInfix = f.isInfix;
    sig.isInline = f.isInline;
    sig.isPublishedApi = tmpl.isPublishedApi;
    sig.loc = f.loc;
    sig.astDecl = &f;
    sig.ownerModule = tmpl.ownerModule;
    sig.ownerNamespace = tmpl.ownerNamespace;
    sig.ownerFileId = tmpl.ownerFileId;

    HirFunction hf;
    hf.loc = f.loc;
    hf.sourceFile = tmpl.sourceFile;
    hf.ownerNamespace = tmpl.ownerNamespace;
    hf.name = instName;
    hf.isInline = f.isInline;
    hf.isPublishedApi = sig.isPublishedApi;
    hf.isExprBody = f.isExprBody;

    if (f.hasReceiver) {
        TypeId recvT = resolveTypeName(f.receiverType, tmpl.sourceFile);
        sig.isExtension = true;
        sig.receiverType = recvT;
        sig.isMutating = f.isMutating;
        hf.isMutating = f.isMutating;
        sig.paramNames.push_back("this");
        sig.paramTypes.push_back(recvT);
        sig.paramDefaults.push_back(nullptr);
        sig.paramIsNoinline.push_back(false);
        sig.paramIsCrossinline.push_back(false);
        hf.paramIsNoinline.push_back(false);
        hf.paramIsCrossinline.push_back(false);
        hf.params.push_back(HirParam{0u, f.loc, "this", recvT});
    }
    uint32_t paramBase = f.hasReceiver ? 1u : 0u;
    // 收集每个类型参数的接口约束（供共享 AnyRef 形参在函数体内调用约束接口方法）
    std::unordered_map<std::string, std::vector<TypeId>> tpIfaceBounds;
    auto collectBound = [&](const std::string& tpName, const AstTypeName& boundAst) {
        if ((boundAst.name == "AnyRef" || boundAst.name == "AnyValue") && boundAst.typeArgs.empty() && !boundAst.isFuncType) {
            return;
        }
        TypeId btid = resolveTypeName(boundAst, tmpl.sourceFile);
        if (m_types.isValid(btid) && m_types.get(btid).kind == TypeKind::Interface) {
            tpIfaceBounds[tpName].push_back(btid);
        }
    };
    for (const auto& tp : f.typeParams) {
        if (tp.hasUpperBound) {
            collectBound(tp.name, tp.upperBound);
        }
    }
    for (const auto& wc : f.whereConstraints) {
        collectBound(wc.paramName, wc.bound);
    }
    if (f.hasReceiver && f.receiverType.typeArgs.empty() && !f.receiverType.isFuncType && tpIfaceBounds.count(f.receiverType.name)) {
        sig.paramInterfaceBounds[0u] = tpIfaceBounds[f.receiverType.name];
    }
    for (size_t pi = 0; pi < f.params.size(); ++pi) {
        TypeId pt = resolveTypeName(f.params[pi].type, tmpl.sourceFile);
        if (f.params[pi].isVararg) {
            sig.varargParamIndex = static_cast<int32_t>(paramBase + static_cast<uint32_t>(pi));
            sig.varargElemType = pt;
            TypeId listTid = instantiateGenericType("List", {pt}, f.params[pi].loc, tmpl.sourceFile);
            if (m_types.isValid(listTid)) {
                pt = listTid;
            }
        }
        if (f.params[pi].type.typeArgs.empty() && !f.params[pi].type.isFuncType && tpIfaceBounds.count(f.params[pi].type.name)) {
            sig.paramInterfaceBounds[paramBase + static_cast<uint32_t>(pi)] = tpIfaceBounds[f.params[pi].type.name];
        }
        sig.paramNames.push_back(f.params[pi].name);
        sig.paramTypes.push_back(pt);
        sig.paramDefaults.push_back(f.params[pi].defaultValue.get());
        sig.paramIsNoinline.push_back(f.params[pi].isNoinline);
        sig.paramIsCrossinline.push_back(f.params[pi].isCrossinline);
        hf.paramIsNoinline.push_back(f.params[pi].isNoinline);
        hf.paramIsCrossinline.push_back(f.params[pi].isCrossinline);
        hf.params.push_back(HirParam{paramBase + static_cast<uint32_t>(pi), f.params[pi].loc, f.params[pi].name, pt});
    }
    if (f.hasReturnType) {
        sig.returnType = resolveTypeName(f.returnType, tmpl.sourceFile);
        sig.returnTypeKnown = true;
    } else if (!f.isExprBody) {
        sig.returnType = m_types.unitType();
        sig.returnTypeKnown = true;
    }
    hf.returnType = sig.returnType;

    uint32_t fid = static_cast<uint32_t>(m_funcSigs.size());
    sig.id = fid;
    sig.typeParamBindings = canonScope.bindings;
    hf.id = fid;
    m_funcSigs.push_back(std::move(sig));
    m_hirMod->functions.push_back(std::move(hf));
    if (m_funcChecked.size() <= fid) {
        m_funcChecked.resize(fid + 1, false);
    }
    m_genericFuncInstCache[cacheKey] = fid;

    if (!m_funcSigs[fid].returnTypeKnown) {
        bool savedInGen = m_inGenericInstantiation;
        m_inGenericInstantiation = true;
        checkFunction(fid, *m_hirMod);
        m_inGenericInstantiation = savedInGen;
        if (!m_types.isValid(outLogicalRetType)) {
            outLogicalRetType = m_funcSigs[fid].returnType;
        }
    } else {
        m_pendingGenericFuncBodies.push_back(PendingGenericFuncBody{fid, canonScope.bindings});
    }

    m_typeParamStack.pop_back();
    return fid;
}

std::unique_ptr<HirExpr> TypeChecker::wrapUncheckedRefCastIfNeeded(std::unique_ptr<HirExpr> expr, TypeId targetType) {
    if (!expr || !m_types.isValid(targetType) || !m_types.isValid(expr->type) || expr->type == targetType || expr->type == m_types.nothingType()) {
        return expr;
    }
    if ((m_types.isReference(expr->type) && m_types.isReference(targetType)) || m_types.canonicalOf(expr->type) == m_types.canonicalOf(targetType) ||
        (m_types.isAggregate(expr->type) && m_types.isAggregate(targetType) && m_types.sizeOf(expr->type) == m_types.sizeOf(targetType))) {
        auto cast = std::make_unique<HirExpr>();
        cast->kind = HirExpr::Kind::UncheckedRefCast;
        cast->loc = expr->loc;
        cast->type = targetType;
        cast->operand = std::move(expr);
        return cast;
    }
    return expr;
}

std::unique_ptr<HirExpr> TypeChecker::tryResolveGenericFuncCall(const AstExpr& expr, const std::string& name, const std::vector<AstCallArgView>& argViews, TypeId expectedType) {
    const FileScope* curFs = currentFileScope();
    std::string lookupName = name;
    if (curFs != nullptr) {
        auto exIt = curFs->exactImports.find(name);
        if (exIt != curFs->exactImports.end()) {
            lookupName = exIt->second.second;
        }
    }
    std::vector<const GenericFuncTemplate*> cands;
    int bestPrio = 0;
    auto collectKey = [&](const std::string& key) {
        auto it = m_genericFuncs.find(key);
        if (it == m_genericFuncs.end()) {
            return;
        }
        for (const auto& tmpl : it->second) {
            if (tmpl.astDecl == nullptr) {
                continue;
            }
            int prio = matchSymbolInCurrentFile(tmpl.astDecl->name, tmpl.ownerModule, tmpl.ownerNamespace, tmpl.ownerFileId, tmpl.astDecl->visibility, tmpl.isPublishedApi, name);
            if (prio > bestPrio) {
                bestPrio = prio;
                cands.clear();
                cands.push_back(&tmpl);
            } else if (prio > 0 && prio == bestPrio) {
                cands.push_back(&tmpl);
            }
        }
    };
    collectKey(lookupName);
    if (lookupName != name) {
        collectKey(name);
    }
    if (cands.empty()) {
        return nullptr;
    }
    std::vector<TypeId> explicitArgs;
    for (const auto& ta : expr.callTypeArgs) {
        TypeId tid = resolveTypeName(ta, m_currentFile);
        if (!m_types.isValid(tid)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        explicitArgs.push_back(tid);
    }

    // 预检非 Lambda 实参以推导类型参数
    std::vector<TypeId> preArgTypes(argViews.size(), INVALID_TYPE_ID);
    std::vector<bool> preArgHadErr(argViews.size(), false);
    for (size_t i = 0; i < argViews.size(); ++i) {
        if (argViews[i].value && argViews[i].value->kind != AstExpr::Kind::Lambda && argViews[i].value->kind != AstExpr::Kind::FuncRef && argViews[i].value->kind != AstExpr::Kind::NullLit) {
            size_t savedErrs = m_diag.items().size();
            auto h = checkExpr(*argViews[i].value, INVALID_TYPE_ID, false);
            if (m_diag.items().size() == savedErrs && m_types.isValid(h->type)) {
                preArgTypes[i] = h->type;
            } else {
                preArgHadErr[i] = true;
                m_diag.truncate(savedErrs);
            }
        }
    }

    for (size_t ti = 0; ti < cands.size(); ++ti) {
        const auto& tmpl = *cands[ti];
        const auto& f = *tmpl.astDecl;
        int32_t varargIdx = -1;
        for (size_t pi = 0; pi < f.params.size(); ++pi) {
            if (f.params[pi].isVararg) {
                varargIdx = static_cast<int32_t>(pi);
                break;
            }
        }
        if (varargIdx < 0 && argViews.size() > f.params.size()) {
            continue;
        }
        std::vector<TypeId> inferArgTypes = preArgTypes;
        if (varargIdx >= 0) {
            // 对 vararg 实参（含 *spread）统一归一为该 vararg 参数的元素类型参与推导
            inferArgTypes.assign(f.params.size(), INVALID_TYPE_ID);
            for (size_t pi = 0; pi < static_cast<size_t>(varargIdx) && pi < preArgTypes.size(); ++pi) {
                inferArgTypes[pi] = preArgTypes[pi];
            }
            for (size_t ai = static_cast<size_t>(varargIdx); ai < argViews.size(); ++ai) {
                TypeId at = preArgTypes[ai];
                if (!m_types.isValid(at)) {
                    continue;
                }
                if (argViews[ai].isSpread) {
                    const TypeInfo& ati = m_types.get(at);
                    if (ati.kind == TypeKind::InlineArray) {
                        inferArgTypes[static_cast<size_t>(varargIdx)] = ati.elemType;
                        break;
                    }
                    if (!ati.genericDisplayArgs.empty()) {
                        inferArgTypes[static_cast<size_t>(varargIdx)] = ati.genericDisplayArgs[0];
                        break;
                    }
                    auto iterOp = lookupOperatorMethod(at, "iterator", {}, false);
                    if (iterOp.found && m_types.isValid(iterOp.returnType)) {
                        auto nextOp = lookupOperatorMethod(iterOp.returnType, "next", {}, true);
                        if (nextOp.found && m_types.isValid(nextOp.returnType)) {
                            inferArgTypes[static_cast<size_t>(varargIdx)] = nextOp.returnType;
                            break;
                        }
                    }
                } else {
                    inferArgTypes[static_cast<size_t>(varargIdx)] = at;
                    break;
                }
            }
        }
        std::vector<TypeId> inferred;
        const AstTypeName* retAst = f.hasReturnType ? &f.returnType : nullptr;
        if (!tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, inferArgTypes, retAst, expectedType, explicitArgs, inferred)) {
            if (cands.size() == 1) {
                bool replayedArgErr = false;
                for (size_t ai = 0; ai < argViews.size(); ++ai) {
                    if (preArgHadErr[ai] && argViews[ai].value) {
                        (void)checkExpr(*argViews[ai].value, INVALID_TYPE_ID, false);
                        replayedArgErr = true;
                    }
                }
                if (!replayedArgErr) {
                    diagError(m_currentFile, expr.loc, "cannot infer type arguments for generic function '" + name + "'; specify them explicitly");
                }
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            continue;
        }
        bool usedSharing = false;
        TypeId logicalRet = INVALID_TYPE_ID;
        std::vector<TypeId> logicalParams;
        uint32_t fid = instantiateGenericFunc(tmpl, ti, inferred, expr.loc, usedSharing, logicalRet, logicalParams);
        if (fid == INVALID_LIR_ID) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        checkPublicInlineAccess(m_funcSigs[fid].visibility, m_funcSigs[fid].isPublishedApi, m_funcSigs[fid].name, expr.loc);
        // 若泛型函数带 vararg，logicalParams 中对应槽位同步包装为 List<logicalElemType>
        if (varargIdx >= 0 && static_cast<size_t>(varargIdx) < logicalParams.size()) {
            TypeId elemT = logicalParams[static_cast<size_t>(varargIdx)];
            TypeId listT = instantiateGenericType("List", {elemT}, expr.loc, m_currentFile);
            if (m_types.isValid(listT)) {
                logicalParams[static_cast<size_t>(varargIdx)] = listT;
            }
        }
        const auto& sig = m_funcSigs[fid];
        FuncSig callSigCopy = sig;
        if (varargIdx >= 0) {
            callSigCopy.varargParamIndex = varargIdx;
            if (static_cast<size_t>(varargIdx) < f.params.size()) {
                GenericTypeArgScope ls;
                for (size_t i = 0; i < f.typeParams.size(); ++i) {
                    ls.bindings[f.typeParams[i].name] = inferred[i];
                }
                m_typeParamStack.push_back(std::move(ls));
                callSigCopy.varargElemType = resolveTypeName(f.params[static_cast<size_t>(varargIdx)].type, tmpl.sourceFile);
                m_typeParamStack.pop_back();
            }
        }
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Call;
        out->loc = expr.loc;
        out->symbolId = fid;
        out->type = sig.returnType;
        out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, sig.paramNames, sig.paramDefaults, 0u, nullptr, &callSigCopy);
        if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
            return wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
        }
        return out;
    }
    return nullptr;
}

std::unique_ptr<HirExpr> TypeChecker::tryResolveGenericExtCall(const AstExpr& expr, std::unique_ptr<HirExpr>& recv, const std::string& mName, const std::vector<AstCallArgView>& argViews, const AstExpr* rawRecvAst, TypeId expectedType) {
    if (!recv || !m_types.isValid(recv->type)) {
        return nullptr;
    }
    const FileScope* curFs = currentFileScope();
    std::string lookupName = mName;
    if (curFs != nullptr) {
        auto exIt = curFs->exactImports.find(mName);
        if (exIt != curFs->exactImports.end()) {
            lookupName = exIt->second.second;
        }
    }
    std::vector<std::pair<int, const GenericFuncTemplate*>> cands;
    auto collectKey = [&](const std::string& key) {
        auto it = m_genericExtFuncs.find(key);
        if (it == m_genericExtFuncs.end()) {
            return;
        }
        for (const auto& tmpl : it->second) {
            if (tmpl.astDecl == nullptr) {
                continue;
            }
            int prio = matchSymbolInCurrentFile(tmpl.astDecl->name, tmpl.ownerModule, tmpl.ownerNamespace, tmpl.ownerFileId, tmpl.astDecl->visibility, tmpl.isPublishedApi, mName);
            if (prio > 0) {
                cands.push_back({prio, &tmpl});
            }
        }
    };
    collectKey(lookupName);
    if (lookupName != mName) {
        collectKey(mName);
    }
    if (cands.empty()) {
        return nullptr;
    }
    std::stable_sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

    std::vector<TypeId> explicitArgs;
    for (const auto& ta : expr.callTypeArgs) {
        TypeId tid = resolveTypeName(ta, m_currentFile);
        if (!m_types.isValid(tid)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        explicitArgs.push_back(tid);
    }

    std::vector<TypeId> preArgTypes(argViews.size(), INVALID_TYPE_ID);
    for (size_t i = 0; i < argViews.size(); ++i) {
        if (argViews[i].value && argViews[i].value->kind != AstExpr::Kind::Lambda && argViews[i].value->kind != AstExpr::Kind::FuncRef && argViews[i].value->kind != AstExpr::Kind::NullLit) {
            size_t savedErrs = m_diag.items().size();
            auto h = checkExpr(*argViews[i].value, INVALID_TYPE_ID, false);
            if (m_diag.items().size() == savedErrs && m_types.isValid(h->type)) {
                preArgTypes[i] = h->type;
            } else {
                m_diag.truncate(savedErrs);
            }
        }
    }

    size_t bestTi = cands.size();
    int bestPrio = -1;
    int bestScore = -1000000;
    std::vector<TypeId> bestInferred;
    size_t fallbackTi = cands.size();
    std::vector<TypeId> fallbackInferred;

    for (size_t ti = 0; ti < cands.size(); ++ti) {
        const auto& tmpl = *cands[ti].second;
        const auto& f = *tmpl.astDecl;
        if (argViews.size() > f.params.size()) {
            continue;
        }
        std::vector<TypeId> candPreArgs = preArgTypes;
        std::vector<TypeId> inferred;
        const AstTypeName* retAst = f.hasReturnType ? &f.returnType : nullptr;
        if (!tryInferGenericArgs(f.typeParams, &f.receiverType, recv->type, f.params, candPreArgs, retAst, expectedType, explicitArgs, inferred)) {
            // 如果是因为接收者类型参数推导出来但 Lambda 返回类型尚未推导（如 x.let { it + 1 }），先检查无参/单参 Lambda！
            std::unordered_set<std::string> pset;
            for (const auto& tp : f.typeParams) {
                pset.insert(tp.name);
            }
            std::unordered_map<std::string, TypeId> partial;
            unifyTypeName(f.receiverType, recv->type, pset, partial);
            for (size_t ai = 0; ai < f.params.size() && ai < candPreArgs.size(); ++ai) {
                if (m_types.isValid(candPreArgs[ai])) {
                    unifyTypeName(f.params[ai].type, candPreArgs[ai], pset, partial);
                }
            }
            // 对 Lambda 实参，在已推导出的部分类型参数下试检查 Lambda 推导其返回类型
            for (size_t ai = 0; ai < f.params.size() && ai < argViews.size(); ++ai) {
                if (argViews[ai].value && argViews[ai].value->kind == AstExpr::Kind::Lambda && f.params[ai].type.isFuncType) {
                    GenericTypeArgScope pscope{partial};
                    m_typeParamStack.push_back(pscope);
                    std::vector<TypeId> lamExpParams;
                    bool isRecvLam = f.params[ai].type.isReceiverFuncType && f.params[ai].type.receiverType != nullptr;
                    bool paramsOk = true;
                    if (isRecvLam) {
                        size_t se = m_diag.items().size();
                        TypeId rt = resolveTypeName(*f.params[ai].type.receiverType, tmpl.sourceFile);
                        if (m_diag.items().size() != se || !m_types.isValid(rt)) {
                            m_diag.truncate(se);
                            paramsOk = false;
                        } else {
                            lamExpParams.push_back(rt);
                        }
                    }
                    for (const auto& fp : f.params[ai].type.funcParamTypes) {
                        size_t se = m_diag.items().size();
                        TypeId pt = resolveTypeName(fp, tmpl.sourceFile);
                        if (m_diag.items().size() != se || !m_types.isValid(pt)) {
                            m_diag.truncate(se);
                            paramsOk = false;
                            break;
                        }
                        lamExpParams.push_back(pt);
                    }
                    m_typeParamStack.pop_back();
                    if (paramsOk) {
                        size_t se = m_diag.items().size();
                        auto lamHir = checkLambdaExpr(*argViews[ai].value, INVALID_TYPE_ID, argViews[ai].implicitLabel, f.isInline, f.params[ai].isCrossinline, &lamExpParams, isRecvLam);
                        if (m_diag.items().size() == se && m_types.isValid(lamHir->type)) {
                            candPreArgs[ai] = lamHir->type;
                        } else {
                            m_diag.truncate(se);
                        }
                    }
                }
            }
            if (!tryInferGenericArgs(f.typeParams, &f.receiverType, recv->type, f.params, candPreArgs, retAst, expectedType, explicitArgs, inferred)) {
                continue;
            }
        }

        // 先试替换接收者与形参类型，在多重载泛型扩展间按实参与形参匹配度择优（避免先入为主选错重载）
        GenericTypeArgScope probeScope;
        for (size_t k = 0; k < f.typeParams.size() && k < inferred.size(); ++k) {
            probeScope.bindings[f.typeParams[k].name] = inferred[k];
        }
        m_typeParamStack.push_back(std::move(probeScope));
        size_t probeDiagSaved = m_diag.items().size();
        TypeId candRecv = resolveTypeName(f.receiverType, tmpl.sourceFile);
        std::vector<TypeId> candParams(f.params.size(), INVALID_TYPE_ID);
        bool typesResolved = (m_diag.items().size() == probeDiagSaved) && m_types.isValid(candRecv);
        for (size_t pi = 0; pi < f.params.size() && typesResolved; ++pi) {
            candParams[pi] = resolveTypeName(f.params[pi].type, tmpl.sourceFile);
            if (m_diag.items().size() != probeDiagSaved || !m_types.isValid(candParams[pi])) {
                typesResolved = false;
            }
        }
        m_diag.truncate(probeDiagSaved);
        m_typeParamStack.pop_back();
        if (!typesResolved || !m_types.isSubtype(recv->type, candRecv)) {
            continue;
        }
        if (fallbackTi == cands.size()) {
            fallbackTi = ti;
            fallbackInferred = inferred;
        }

        int score = (recv->type == candRecv) ? 20 : 10;
        std::vector<bool> bound(f.params.size(), false);
        bool argsOk = true;
        bool sawNamed = false;
        for (size_t ai = 0; ai < argViews.size(); ++ai) {
            size_t pi = f.params.size();
            if (argViews[ai].name.empty()) {
                if (sawNamed) {
                    argsOk = false;
                    break;
                }
                pi = ai;
            } else {
                sawNamed = true;
                for (size_t j = 0; j < f.params.size(); ++j) {
                    if (f.params[j].name == argViews[ai].name) {
                        pi = j;
                        break;
                    }
                }
            }
            if (pi >= f.params.size() || bound[pi]) {
                argsOk = false;
                break;
            }
            bound[pi] = true;
            const AstExpr* av = argViews[ai].value;
            if (av == nullptr) {
                argsOk = false;
                break;
            }
            if (av->kind == AstExpr::Kind::IntLit || av->kind == AstExpr::Kind::FloatLit) {
                uint64_t bits = 0;
                std::string err;
                if (!checkLiteralFitsType(*av, candParams[pi], bits, err)) {
                    argsOk = false;
                    break;
                }
                score += scoreLiteralSpecificity(*av, candParams[pi]);
            } else if (av->kind == AstExpr::Kind::Lambda || av->kind == AstExpr::Kind::FuncRef) {
                int lfScore = 0;
                if (!canMatchLambdaOrFuncRef(*av, candParams[pi], lfScore)) {
                    argsOk = false;
                    break;
                }
                score += lfScore;
            } else if (av->kind == AstExpr::Kind::NullLit) {
                if (!m_types.isNullable(candParams[pi])) {
                    argsOk = false;
                    break;
                }
                score += 10;
            } else if (m_types.isValid(candPreArgs[ai])) {
                if (!m_types.isSubtype(candPreArgs[ai], candParams[pi])) {
                    argsOk = false;
                    break;
                }
                if (candPreArgs[ai] == candParams[pi]) {
                    score += 20;
                } else if (candParams[pi] == m_types.anyRefType()) {
                    score += 6;
                } else {
                    score += 12;
                }
            }
        }
        int defaultsUsed = 0;
        for (size_t pi = 0; pi < f.params.size() && argsOk; ++pi) {
            if (!bound[pi]) {
                if (f.params[pi].defaultValue == nullptr) {
                    argsOk = false;
                } else {
                    ++defaultsUsed;
                }
            }
        }
        if (!argsOk) {
            continue;
        }
        score -= defaultsUsed;
        int prio = cands[ti].first;
        if (bestTi == cands.size() || prio > bestPrio || (prio == bestPrio && score > bestScore)) {
            bestTi = ti;
            bestPrio = prio;
            bestScore = score;
            bestInferred = std::move(inferred);
        }
    }

    size_t chosenTi = (bestTi < cands.size()) ? bestTi : fallbackTi;
    if (chosenTi >= cands.size()) {
        return nullptr;
    }
    const auto& tmpl = *cands[chosenTi].second;
    std::vector<TypeId> chosenInferred = (bestTi < cands.size()) ? std::move(bestInferred) : std::move(fallbackInferred);
    bool usedSharing = false;
    TypeId logicalRet = INVALID_TYPE_ID;
    std::vector<TypeId> logicalParams;
    uint32_t fid = instantiateGenericFunc(tmpl, chosenTi, chosenInferred, expr.loc, usedSharing, logicalRet, logicalParams);
    if (fid == INVALID_LIR_ID) {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    // 验证接收者类型与实例化后的逻辑接收者类型兼容
    if (logicalParams.empty() || !m_types.isSubtype(recv->type, logicalParams[0])) {
        return nullptr;
    }
    checkPublicInlineAccess(m_funcSigs[fid].visibility, m_funcSigs[fid].isPublishedApi, m_funcSigs[fid].name, expr.loc);
    const auto& sig = m_funcSigs[fid];
    if (sig.isMutating) {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::MethodCall;
        out->loc = expr.loc;
        out->symbolId = fid;
        out->isMutatingCall = true;
        std::string errReason;
        if (!rawRecvAst || !checkLValue(*rawRecvAst, out->mutatingLValue, true, errReason)) {
            diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' on immutable or temporary value (" + errReason + ")");
        }
        out->object = std::move(recv);
        out->type = sig.returnType;
        out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, sig.paramNames, sig.paramDefaults, 1u, nullptr, &sig);
        if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
            return wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
        }
        return out;
    }
    auto ordered = checkAndOrderCallArgs(argViews, logicalParams, sig.paramNames, sig.paramDefaults, 1u, nullptr, &sig);
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Call;
    out->loc = expr.loc;
    out->symbolId = fid;
    out->type = sig.returnType;
    out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(std::move(recv), sig.paramTypes[0], expr.loc, nullptr)});
    for (auto& a : ordered) {
        out->callArgs.push_back(std::move(a));
    }
    if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
        return wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::tryResolveGenericTypeCtorCall(const AstExpr& expr, const std::string& typeName, const std::vector<AstCallArgView>& argViews, TypeId expectedType) {
    const auto* tmpl = lookupGenericTypeTemplate(typeName, m_currentFile);
    if (tmpl == nullptr || tmpl->astDecl == nullptr) {
        return nullptr;
    }
    const auto& decl = *tmpl->astDecl;
    if (decl.kind != AstTypeDeclKind::Class && decl.kind != AstTypeDeclKind::Struct) {
        return nullptr;
    }
    std::vector<TypeId> explicitArgs;
    for (const auto& ta : expr.callTypeArgs) {
        TypeId tid = resolveTypeName(ta, m_currentFile);
        if (!m_types.isValid(tid)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        explicitArgs.push_back(tid);
    }

    std::vector<TypeId> typeArgs;
    if (!explicitArgs.empty()) {
        typeArgs = explicitArgs;
    } else {
        std::vector<TypeId> preArgTypes(argViews.size(), INVALID_TYPE_ID);
        for (size_t i = 0; i < argViews.size(); ++i) {
            if (argViews[i].value && argViews[i].value->kind != AstExpr::Kind::Lambda && argViews[i].value->kind != AstExpr::Kind::NullLit) {
                size_t se = m_diag.items().size();
                auto h = checkExpr(*argViews[i].value, INVALID_TYPE_ID, false);
                if (m_diag.items().size() == se && m_types.isValid(h->type)) {
                    preArgTypes[i] = h->type;
                } else {
                    m_diag.truncate(se);
                }
            }
        }
        // 也可从 expectedType 推导（如 val h: Holder<String?> = Holder(null)）
        AstTypeName selfRet;
        selfRet.name = tmpl->name;
        for (const auto& tp : decl.typeParams) {
            AstTypeName argTn;
            argTn.name = tp.name;
            selfRet.typeArgs.push_back(std::move(argTn));
        }
        if (!tryInferGenericArgs(decl.typeParams, nullptr, INVALID_TYPE_ID, decl.primaryParams, preArgTypes, &selfRet, expectedType, {}, typeArgs)) {
            diagError(m_currentFile, expr.loc, "cannot infer type arguments for generic type '" + typeName + "'; specify them explicitly");
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
    }

    TypeId instTid = instantiateGenericType(typeName, typeArgs, expr.loc, m_currentFile);
    if (!m_types.isValid(instTid)) {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    const auto& meta = m_structs[instTid];
    checkPublicInlineAccess(meta.visibility, meta.isPublishedApi, m_types.nameOf(instTid), expr.loc);
    uint32_t ctorId = meta.primaryCtorFuncId;
    if (ctorId == INVALID_LIR_ID) {
        diagError(m_currentFile, expr.loc, "type '" + m_types.nameOf(instTid) + "' has no primary constructor");
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    const auto& ctorSig = m_funcSigs[ctorId];
    std::vector<TypeId> logicalParams = ctorSig.paramTypes;
    if (auto lpit = meta.logicalMethodParamTypes.find(ctorId); lpit != meta.logicalMethodParamTypes.end()) {
        logicalParams = lpit->second;
    }
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Call;
    out->loc = expr.loc;
    out->symbolId = ctorId;
    out->type = instTid;
    out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, ctorSig.paramNames, ctorSig.paramDefaults, 0u);
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::tryResolveGenericEnumVariantCall(const AstExpr& expr, const std::string& enumName, const std::string& varName, const std::vector<AstCallArgView>& argViews, TypeId expectedType) {
    const auto* tmpl = lookupGenericTypeTemplate(enumName, m_currentFile);
    if (tmpl == nullptr || tmpl->astDecl == nullptr || tmpl->astDecl->kind != AstTypeDeclKind::Enum) {
        return nullptr;
    }
    const auto& decl = *tmpl->astDecl;
    const AstEnumVariantDecl* targetVar = nullptr;
    uint32_t varIdx = 0;
    for (size_t vi = 0; vi < decl.enumVariants.size(); ++vi) {
        if (decl.enumVariants[vi].name == varName) {
            targetVar = &decl.enumVariants[vi];
            varIdx = static_cast<uint32_t>(vi);
            break;
        }
    }
    if (targetVar == nullptr) {
        return nullptr;
    }

    std::vector<TypeId> explicitArgs;
    for (const auto& ta : expr.callTypeArgs) {
        TypeId tid = resolveTypeName(ta, m_currentFile);
        if (!m_types.isValid(tid)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        explicitArgs.push_back(tid);
    }

    std::vector<TypeId> typeArgs;
    if (!explicitArgs.empty()) {
        typeArgs = explicitArgs;
    } else {
        std::vector<TypeId> preArgTypes(argViews.size(), INVALID_TYPE_ID);
        for (size_t i = 0; i < argViews.size(); ++i) {
            if (argViews[i].value && argViews[i].value->kind != AstExpr::Kind::Lambda && argViews[i].value->kind != AstExpr::Kind::NullLit) {
                size_t se = m_diag.items().size();
                auto h = checkExpr(*argViews[i].value, INVALID_TYPE_ID, false);
                if (m_diag.items().size() == se && m_types.isValid(h->type)) {
                    preArgTypes[i] = h->type;
                } else {
                    m_diag.truncate(se);
                }
            }
        }
        AstTypeName selfRet;
        selfRet.name = tmpl->name;
        for (const auto& tp : decl.typeParams) {
            AstTypeName argTn;
            argTn.name = tp.name;
            selfRet.typeArgs.push_back(std::move(argTn));
        }
        if (!tryInferGenericArgs(decl.typeParams, nullptr, INVALID_TYPE_ID, targetVar->params, preArgTypes, &selfRet, expectedType, {}, typeArgs)) {
            diagError(m_currentFile, expr.loc, "cannot infer type arguments for generic enum variant '" + enumName + "." + varName + "'; specify them explicitly");
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
    }

    TypeId instTid = instantiateGenericType(enumName, typeArgs, expr.loc, m_currentFile);
    if (!m_types.isValid(instTid)) {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    const auto& meta = m_structs[instTid];
    const auto& vm = meta.enumVariants[varIdx];
    std::vector<TypeId> logicalFieldTypes = vm.fieldTypes;
    if (auto lfit = meta.logicalEnumVariantFieldTypes.find(varIdx); lfit != meta.logicalEnumVariantFieldTypes.end()) {
        logicalFieldTypes = lfit->second;
    }
    std::vector<const AstExpr*> defs(vm.fieldTypes.size(), nullptr);
    auto ordered = checkAndOrderCallArgs(argViews, logicalFieldTypes, vm.fieldNames, defs, 0u);
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::EnumConstruct;
    out->loc = expr.loc;
    out->type = instTid;
    out->enumVariantIndex = vm.ordinal;
    out->enumPayloadArgs.resize(vm.fieldTypes.size());
    for (auto& a : ordered) {
        if (a.paramIndex < out->enumPayloadArgs.size()) {
            out->enumPayloadArgs[a.paramIndex] = coerceExprToType(std::move(a.value), vm.fieldTypes[a.paramIndex], expr.loc, nullptr);
        }
    }
    return out;
}

bool TypeChecker::canInferSharedGenericTargetFromStatic(TypeId lhsType, TypeId targetType) const {
    if (!m_types.isValid(targetType)) {
        return true;
    }
    TypeId tgtBase = m_types.unwrapNullable(targetType);
    const TypeInfo& ti = m_types.get(tgtBase);
    bool hasSharedRefArg = false;
    for (bool sh : ti.genericArgIsShared) {
        if (sh) {
            hasSharedRefArg = true;
            break;
        }
    }
    if (!hasSharedRefArg) {
        // 无被共享的引用实参（例如全值类型实参 Boxed<Int> 或非泛型类型），运行期可精确判定
        return true;
    }
    if (!m_types.isValid(lhsType)) {
        return false;
    }
    TypeId lhsBase = m_types.unwrapNullable(lhsType);
    if (lhsBase == tgtBase) {
        return true;
    }
    // 若 lhsBase 是 tgtBase 的子类型（如具体类向上转泛型接口），静态必然已知
    if (m_types.isSubtype(lhsBase, tgtBase)) {
        return true;
    }
    // 若 tgtBase 实现了 lhsBase（如 lhs: List<Foo>, target: ArrayList<Foo>），检查 lhsBase 是否携带了覆盖 tgtBase 所有共享位置的具体类型实参
    bool tgtImplementsLhs = false;
    for (TypeId iid : ti.implementedInterfaces) {
        if (iid == lhsBase) {
            tgtImplementsLhs = true;
            break;
        }
    }
    if (!tgtImplementsLhs) {
        return false;
    }
    const TypeInfo& li = m_types.get(lhsBase);
    if (li.genericDisplayArgs.empty()) {
        return false;
    }
    // 确认 tgtBase 的每个共享引用实参都出现在 lhsBase 的精确类型实参中
    for (size_t i = 0; i < ti.genericDisplayArgs.size(); ++i) {
        if (!ti.genericArgIsShared[i]) {
            continue;
        }
        bool foundInLhs = false;
        for (TypeId la : li.genericDisplayArgs) {
            if (la == ti.genericDisplayArgs[i]) {
                foundInLhs = true;
                break;
            }
        }
        if (!foundInLhs) {
            return false;
        }
    }
    return true;
}

bool TypeChecker::extractResultTypes(TypeId tid, TypeId& outOkType, TypeId& outErrType) const {
    if (!m_types.isValid(tid) || m_types.isNullable(tid)) {
        return false;
    }
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind != TypeKind::Enum || ti.genericBaseName != "Result" || ti.genericDisplayArgs.size() != 2) {
        return false;
    }
    if (ti.enumVariants.size() < 2 || ti.enumVariants[0].name != "Ok" || ti.enumVariants[1].name != "Err") {
        return false;
    }
    outOkType = ti.genericDisplayArgs[0];
    outErrType = ti.genericDisplayArgs[1];
    return m_types.isValid(outOkType) && m_types.isValid(outErrType);
}

TypeId TypeChecker::ensureBoxedClass(TypeId valueType, const SourceLoc& loc) {
    // 1. 若当前模块（或 std）定义了泛型 class Boxed<T : AnyValue>，优先使用之
    if (lookupGenericTypeTemplate("Boxed", m_currentFile) != nullptr) {
        return instantiateGenericType("Boxed", {valueType}, loc, m_currentFile);
    }
    // 2. 否则按需自动合成标准 Boxed<T> 引用类（用于二期独立测试与 toAny()）
    auto it = m_autoBoxedClasses.find(valueType);
    if (it != m_autoBoxedClasses.end()) {
        return it->second;
    }
    std::string dispName = "Boxed<" + m_types.nameOf(valueType) + ">";
    std::string mangName = "Boxed$" + m_types.get(valueType).mangleName;
    TypeId clsId = m_types.reserveClass(dispName, mangName, false, false, false, false, false);
    m_types.setGenericMetadata(clsId, "Boxed", dispName, {valueType}, {false});

    StructFieldInfo valField;
    valField.name = "value";
    valField.type = valueType;
    valField.isVal = true;
    valField.isPrimaryParam = true;
    m_types.finalizeClassLayout(clsId, {valField});

    StructMeta meta;
    meta.typeId = clsId;
    meta.sourceFile = m_currentFile;
    meta.declKind = AstTypeDeclKind::Class;
    meta.visibility = AstVisibility::Public;
    meta.hasPrimaryCtor = true;
    meta.resolved = true;
    meta.fieldIndexByName["value"] = 0u;
    PropMeta pm;
    pm.name = "value";
    pm.loc = loc;
    pm.visibility = AstVisibility::Public;
    pm.isVal = true;
    pm.hasBackingField = true;
    pm.physicalFieldIndex = 0u;
    pm.type = valueType;
    meta.props["value"] = pm;
    meta.propOrder.push_back("value");

    // 合成主构造器 Boxed<T>(value: T)
    uint32_t ctorId = static_cast<uint32_t>(m_funcSigs.size());
    FuncSig csig;
    csig.id = ctorId;
    csig.name = mangName + ".<init>";
    csig.sourceFile = m_currentFile;
    csig.visibility = AstVisibility::Public;
    csig.isCtor = true;
    csig.ownerStructType = clsId;
    csig.paramNames = {"value"};
    csig.paramTypes = {valueType};
    csig.paramDefaults = {nullptr};
    csig.returnType = clsId;
    csig.returnTypeKnown = true;

    HirFunction chf;
    chf.id = ctorId;
    chf.loc = loc;
    chf.sourceFile = m_currentFile;
    chf.name = csig.name;
    chf.isExprBody = true;
    chf.isCtor = true;
    chf.isClassMethod = true;
    chf.ownerStructType = clsId;
    chf.params.push_back(HirParam{0u, loc, "value", valueType});
    chf.returnType = clsId;
    chf.localCount = 2u;

    auto body = std::make_unique<HirExpr>();
    body->kind = HirExpr::Kind::Block;
    body->loc = loc;
    body->type = clsId;
    auto allocStmt = std::make_unique<HirStmt>();
    allocStmt->kind = HirStmt::Kind::VarDecl;
    allocStmt->loc = loc;
    allocStmt->varId = 1u;
    allocStmt->isVal = true;
    allocStmt->varType = clsId;
    allocStmt->varName = "$self";
    auto allocExpr = std::make_unique<HirExpr>();
    allocExpr->kind = HirExpr::Kind::ClassAlloc;
    allocExpr->loc = loc;
    allocExpr->type = clsId;
    allocStmt->value = std::move(allocExpr);
    body->stmts.push_back(std::move(allocStmt));

    auto setStmt = std::make_unique<HirStmt>();
    setStmt->kind = HirStmt::Kind::Assign;
    setStmt->loc = loc;
    setStmt->lvalue.rootKind = HirLValue::RootKind::Local;
    setStmt->lvalue.rootId = 1u;
    setStmt->lvalue.rootType = clsId;
    HirLValueStep fstep;
    fstep.kind = HirLValueStep::Kind::ClassField;
    fstep.loc = loc;
    fstep.fieldIndex = 0u;
    fstep.resultType = valueType;
    setStmt->lvalue.steps.push_back(std::move(fstep));
    auto valRef = std::make_unique<HirExpr>();
    valRef->kind = HirExpr::Kind::ParamRef;
    valRef->loc = loc;
    valRef->symbolId = 0u;
    valRef->type = valueType;
    setStmt->value = std::move(valRef);
    body->stmts.push_back(std::move(setStmt));

    auto retSelf = std::make_unique<HirExpr>();
    retSelf->kind = HirExpr::Kind::LocalRef;
    retSelf->loc = loc;
    retSelf->symbolId = 1u;
    retSelf->type = clsId;
    body->tailExpr = std::move(retSelf);
    chf.body = std::move(body);

    m_funcSigs.push_back(std::move(csig));
    m_hirMod->functions.push_back(std::move(chf));
    if (m_funcChecked.size() <= ctorId) {
        m_funcChecked.resize(ctorId + 1, false);
    }
    m_funcChecked[ctorId] = true;
    meta.primaryCtorFuncId = ctorId;

    // 合成委托给 value 的 toString / hashCode / equals 并填入 base_vtable
    auto makeBoxMethod = [&](const std::string& mname, TypeId retT, const std::vector<HirParam>& extraParams, std::unique_ptr<HirExpr> mbody) {
        uint32_t mid = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig msig;
        msig.id = mid;
        msig.name = mangName + "." + mname;
        msig.sourceFile = m_currentFile;
        msig.visibility = AstVisibility::Public;
        msig.isClassMethod = true;
        msig.ownerStructType = clsId;
        msig.paramNames.push_back("this");
        msig.paramTypes.push_back(clsId);
        msig.paramDefaults.push_back(nullptr);
        msig.returnType = retT;
        msig.returnTypeKnown = true;

        HirFunction mhf;
        mhf.id = mid;
        mhf.loc = loc;
        mhf.sourceFile = m_currentFile;
        mhf.name = msig.name;
        mhf.isExprBody = true;
        mhf.isClassMethod = true;
        mhf.ownerStructType = clsId;
        mhf.params.push_back(HirParam{0u, loc, "this", clsId});
        for (const auto& ep : extraParams) {
            msig.paramNames.push_back(ep.name);
            msig.paramTypes.push_back(ep.type);
            msig.paramDefaults.push_back(nullptr);
            mhf.params.push_back(ep);
        }
        mhf.returnType = retT;
        mhf.localCount = static_cast<uint32_t>(mhf.params.size());
        mhf.body = std::move(mbody);

        m_funcSigs.push_back(std::move(msig));
        m_hirMod->functions.push_back(std::move(mhf));
        if (m_funcChecked.size() <= mid) {
            m_funcChecked.resize(mid + 1, false);
        }
        m_funcChecked[mid] = true;
        return mid;
    };

    auto makeFieldRead = [&](uint32_t paramId) {
        auto obj = std::make_unique<HirExpr>();
        obj->kind = HirExpr::Kind::ParamRef;
        obj->loc = loc;
        obj->symbolId = paramId;
        obj->type = clsId;
        auto fld = std::make_unique<HirExpr>();
        fld->kind = HirExpr::Kind::ClassFieldAccess;
        fld->loc = loc;
        fld->type = valueType;
        fld->fieldIndex = 0u;
        fld->object = std::move(obj);
        return fld;
    };

    auto tsExpr = std::make_unique<HirExpr>();
    tsExpr->kind = HirExpr::Kind::ToString;
    tsExpr->loc = loc;
    tsExpr->type = m_types.stringType();
    tsExpr->operand = makeFieldRead(0u);
    uint32_t tsId = makeBoxMethod("toString", m_types.stringType(), {}, std::move(tsExpr));

    auto hcExpr = std::make_unique<HirExpr>();
    hcExpr->kind = HirExpr::Kind::HashCode;
    hcExpr->loc = loc;
    hcExpr->type = m_types.intType();
    hcExpr->operand = makeFieldRead(0u);
    uint32_t hcId = makeBoxMethod("hashCode", m_types.intType(), {}, std::move(hcExpr));

    // anyEquals(this: Boxed<T>, other: AnyRef?) -> other is Boxed<T> && this.value == (other as Boxed<T>).value
    auto otherParam = std::make_unique<HirExpr>();
    otherParam->kind = HirExpr::Kind::ParamRef;
    otherParam->loc = loc;
    otherParam->symbolId = 1u;
    otherParam->type = m_types.internNullable(m_types.anyRefType());

    auto isSame = std::make_unique<HirExpr>();
    isSame->kind = HirExpr::Kind::TypeCheck;
    isSame->loc = loc;
    isSame->type = m_types.booleanType();
    isSame->object = std::move(otherParam);
    isSame->castTargetType = clsId;

    auto otherParam2 = std::make_unique<HirExpr>();
    otherParam2->kind = HirExpr::Kind::ParamRef;
    otherParam2->loc = loc;
    otherParam2->symbolId = 1u;
    otherParam2->type = m_types.internNullable(m_types.anyRefType());
    auto castOther = std::make_unique<HirExpr>();
    castOther->kind = HirExpr::Kind::UncheckedRefCast;
    castOther->loc = loc;
    castOther->type = clsId;
    castOther->operand = std::move(otherParam2);
    auto otherFld = std::make_unique<HirExpr>();
    otherFld->kind = HirExpr::Kind::ClassFieldAccess;
    otherFld->loc = loc;
    otherFld->type = valueType;
    otherFld->fieldIndex = 0u;
    otherFld->object = std::move(castOther);

    auto valEq = std::make_unique<HirExpr>();
    valEq->kind = HirExpr::Kind::Equals;
    valEq->loc = loc;
    valEq->type = m_types.booleanType();
    valEq->lhs = makeFieldRead(0u);
    valEq->rhs = std::move(otherFld);

    auto falseLit = std::make_unique<HirExpr>();
    falseLit->kind = HirExpr::Kind::BoolLit;
    falseLit->loc = loc;
    falseLit->type = m_types.booleanType();
    falseLit->boolValue = false;

    auto eqIf = std::make_unique<HirExpr>();
    eqIf->kind = HirExpr::Kind::If;
    eqIf->loc = loc;
    eqIf->type = m_types.booleanType();
    eqIf->cond = std::move(isSame);
    eqIf->thenBranch = std::move(valEq);
    eqIf->elseBranch = std::move(falseLit);

    uint32_t anyEqId = makeBoxMethod("$anyEquals", m_types.booleanType(), {HirParam{1u, loc, "other", m_types.internNullable(m_types.anyRefType())}}, std::move(eqIf));

    meta.toStringFuncId = tsId;
    meta.hashCodeFuncId = hcId;
    meta.anyEqualsFuncId = anyEqId;
    m_types.setTypeBaseVTable(clsId, tsId, hcId, anyEqId);

    m_structs.emplace(clsId, std::move(meta));
    m_autoBoxedClasses[valueType] = clsId;
    return clsId;
}

} // namespace yk
