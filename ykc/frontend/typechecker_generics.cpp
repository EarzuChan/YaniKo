#include "frontend/typechecker.hpp"
#include "frontend/hir_slots.hpp"
#include "yaniko/detail/type_id.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <unordered_set>

namespace yk {
static bool hasGenericIdentity(const TypeTable& types, TypeId id) {
    if (!types.isValid(id))
        return false;
    const auto& info = types.get(types.unwrapNullable(id));
    return ((info.kind == TypeKind::Class || info.kind == TypeKind::Interface) && !info.genericDisplayArgs.empty()) || info.kind == TypeKind::RawArray;
}

static bool hasClassContext(const TypeTable& types, TypeId id) {
    return hasGenericIdentity(types, id) && types.get(types.unwrapNullable(id)).kind == TypeKind::Class;
}

// 值视图可从不可变、非空的主构造字段 Array<T> 投影实参。仅接受声明直接绑定所有者 T 的情形
static bool arrayBackedOwner(const TypeTable& types, const SymTypeTable& syms, TypeId owner, SymDeclId decl, const AstTypeDecl* ast, const std::vector<SymTypeId>& fields) {
    if (!types.isValid(owner) || fields.empty() || !ast || ast->primaryParams.empty() || !ast->primaryParams.front().hasValVar || !ast->secondaryCtors.empty())
        return false;
    const auto& info = types.get(owner);
    if (info.kind != TypeKind::Struct || info.genericDisplayArgs.size() != 1 || info.fields.empty())
        return false;
    const auto& f = info.fields.front();
    const auto& sym = syms.get(fields.front());
    const auto& arg = syms.get(sym.elem);
    return f.isPrimaryParam && f.isVal && !types.isNullable(f.type) && types.get(f.type).isBuiltinArray && sym.kind == SymTypeKind::BuiltinArray && arg.kind == SymTypeKind::TypeParam && arg.isOwnerParam && arg.paramDecl == decl &&
           arg.paramIndex == 0;
}

TypeChecker::GenericTypeArgScope TypeChecker::interfaceTypeScope(TypeId id) const {
    GenericTypeArgScope scope;
    if (auto* decl = m_interfaces.at(id).astDecl) {
        auto& args = m_types.get(id).genericDisplayArgs;
        for (size_t i = 0; i < decl->typeParams.size() && i < args.size(); ++i)
            scope.bindings.emplace(decl->typeParams[i].name, args[i]);
    }
    return scope;
}

TypeChecker::FuncSig TypeChecker::logicalMethod(const StructMeta& meta, uint32_t id) const {
    FuncSig sig = m_funcSigs[id];
    if (auto it = meta.logicalMethodParamTypes.find(id); it != meta.logicalMethodParamTypes.end())
        sig.paramTypes = it->second;
    if (auto it = meta.logicalMethodRetTypes.find(id); it != meta.logicalMethodRetTypes.end())
        sig.returnType = it->second;
    return sig;
}

void TypeChecker::projectInheritedMembers(StructMeta& meta) {
    const auto& interfaces = m_types.get(meta.typeId).implementedInterfaces;
    for (auto& [id, origin] : meta.inheritedMembers) {
        const auto* decl = m_interfaces.at(origin.iface).astDecl;
        TypeId view = INVALID_TYPE_ID;
        for (TypeId candidate : interfaces) {
            if (m_interfaces.at(candidate).astDecl != decl)
                continue;
            if (m_types.isValid(view) && view != candidate) {
                diagError(meta.sourceFile, meta.astDecl->loc, "ambiguous inherited interface signature");
                return;
            }
            view = candidate;
        }
        if (!m_types.isValid(view) || origin.slot >= m_interfaces.at(view).slots.size()) {
            diagError(meta.sourceFile, meta.astDecl->loc, "missing inherited interface signature");
            continue;
        }
        origin.iface = view;
        const auto& slot = m_interfaces.at(view).slots[origin.slot];
        auto& params = meta.logicalMethodParamTypes[id];
        params = {meta.typeId};
        params.insert(params.end(), slot.paramTypes.begin(), slot.paramTypes.end());
        meta.logicalMethodRetTypes[id] = slot.returnType;
        if (slot.kind == InterfaceSlotSpec::Kind::PropGet)
            meta.logicalFieldTypes[slot.name] = slot.returnType;
    }
}

namespace {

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

bool astTypeMentionsTypeParam(const AstTypeName& tn, const std::unordered_set<std::string>& tparams, std::string& outParam) {
    if (tn.typeArgs.empty() && !tn.isFuncType && tparams.count(tn.name)) {
        outParam = tn.name;
        return true;
    }
    if (tn.receiverType && astTypeMentionsTypeParam(*tn.receiverType, tparams, outParam)) {
        return true;
    }
    for (const auto& fp : tn.funcParamTypes) {
        if (astTypeMentionsTypeParam(fp, tparams, outParam)) {
            return true;
        }
    }
    if (tn.funcReturnType && astTypeMentionsTypeParam(*tn.funcReturnType, tparams, outParam)) {
        return true;
    }
    for (const auto& ta : tn.typeArgs) {
        if (astTypeMentionsTypeParam(ta, tparams, outParam)) {
            return true;
        }
    }
    return false;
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

    // 扫描泛型模板中对 std.ffi.MemScope.pin / pinValue（含调用与 ::pin / ::pinValue 方法引用）的未约束类型参数用法
    auto hasNonMemScopeMemberNamed = [&](const std::string& methodName) -> bool {
        if (m_genericExtFuncs.count(methodName) || m_extFuncs.count(methodName)) {
            return true;
        }
        for (const auto& [tid, smeta] : m_structs) {
            if (!isStdFfiMemScopeType(tid) && (smeta.methodOverloads.count(methodName) || smeta.genericMethods.count(methodName) || smeta.memberExtFuncs.count(methodName))) {
                return true;
            }
        }
        for (const auto& [iid, imeta] : m_interfaces) {
            (void)iid;
            for (const auto& am : imeta.abstractMethods) {
                if (am.name == methodName) {
                    return true;
                }
            }
        }
        return false;
    };
    const bool nonMemScopeMemberPinExists = hasNonMemScopeMemberNamed("pin");
    const bool nonMemScopeMemberPinValueExists = hasNonMemScopeMemberNamed("pinValue");

    struct TemplatePinEnv {
        std::unordered_map<std::string, const AstTypeName*> declTypes;
        std::unordered_map<std::string, const AstExpr*> initExprs;
    };
    auto checkTemplateMemScopePin = [&](const AstExpr* root, const std::unordered_set<std::string>& pset, const std::string& file, const TemplatePinEnv& baseEnv, const AstTypeName* retTypeAnnot) {
        if (root == nullptr || pset.empty()) {
            return;
        }
        auto isMemScopeAccessibleInFile = [&]() -> bool {
            if (lookupNamedType("MemScope", file) != INVALID_TYPE_ID) {
                return true;
            }
            const FileScope* fs = fileScopeByPath(file);
            if (fs != nullptr) {
                if (fs->namespaceName == "std.ffi") {
                    return true;
                }
                for (const auto& w : fs->wildcardImports) {
                    if (w == "std.ffi") {
                        return true;
                    }
                }
                for (const auto& [alias, target] : fs->exactImports) {
                    (void)alias;
                    if (target.first == "std.ffi") {
                        return true;
                    }
                }
            }
            return false;
        };
        if (!isMemScopeAccessibleInFile()) {
            return;
        }

        auto isMemScopeNamedExpr = [&](const AstExpr* obj, const TemplatePinEnv& env, bool inMemScopeLam, const std::string& mName, bool isTypeQualifier) -> bool {
            if (obj == nullptr) {
                if (inMemScopeLam) {
                    return true;
                }
                if (auto tit = env.declTypes.find("this"); tit != env.declTypes.end()) {
                    TypeId tid = resolveTypeName(*tit->second, file);
                    if (m_types.isValid(tid)) {
                        return isStdFfiMemScopeType(tid);
                    }
                }
                return false;
            }
            if (isTypeQualifier && obj->kind == AstExpr::Kind::Ident) {
                TypeId tid = lookupNamedType(obj->name, file);
                if (m_types.isValid(tid)) {
                    return isStdFfiMemScopeType(tid);
                }
            }
            if (obj->kind == AstExpr::Kind::This) {
                if (auto tit = env.declTypes.find("this"); tit != env.declTypes.end()) {
                    TypeId tid = resolveTypeName(*tit->second, file);
                    if (m_types.isValid(tid)) {
                        return isStdFfiMemScopeType(tid);
                    }
                }
                return inMemScopeLam;
            }
            if (obj->kind == AstExpr::Kind::Ident) {
                auto it = env.declTypes.find(obj->name);
                if (it != env.declTypes.end()) {
                    std::string dummy;
                    if (!astTypeMentionsTypeParam(*it->second, pset, dummy)) {
                        TypeId tid = resolveTypeName(*it->second, file);
                        if (m_types.isValid(tid)) {
                            return isStdFfiMemScopeType(tid);
                        }
                    }
                }
            }
            if (obj->kind == AstExpr::Kind::TypeCast) {
                TypeId tid = resolveTypeName(obj->targetType, file);
                if (m_types.isValid(tid)) {
                    return isStdFfiMemScopeType(tid);
                }
            }
            return !(mName == "pin" ? nonMemScopeMemberPinExists : nonMemScopeMemberPinValueExists);
        };

        auto exprMentionsTypeParam = [&](auto& self, const AstExpr* e, const TemplatePinEnv& env, std::string& outParam, std::unordered_set<const AstExpr*>& visiting) -> bool {
            if (e == nullptr || !visiting.insert(e).second) {
                return false;
            }
            for (const auto& ta : e->callTypeArgs) {
                if (astTypeMentionsTypeParam(ta, pset, outParam)) {
                    return true;
                }
            }
            if (e->kind == AstExpr::Kind::TypeCast || e->kind == AstExpr::Kind::TypeCheck) {
                if (astTypeMentionsTypeParam(e->targetType, pset, outParam)) {
                    return true;
                }
            }
            if (e->kind == AstExpr::Kind::Ident) {
                if (auto dit = env.declTypes.find(e->name); dit != env.declTypes.end()) {
                    if (astTypeMentionsTypeParam(*dit->second, pset, outParam)) {
                        return true;
                    }
                }
                if (auto iit = env.initExprs.find(e->name); iit != env.initExprs.end()) {
                    if (self(self, iit->second, env, outParam, visiting)) {
                        return true;
                    }
                }
            }
            if (self(self, e->object.get(), env, outParam, visiting) || self(self, e->operand.get(), env, outParam, visiting) || self(self, e->lhs.get(), env, outParam, visiting) || self(self, e->rhs.get(), env, outParam, visiting)) {
                return true;
            }
            for (const auto& ca : e->callArgs) {
                if (self(self, ca.value.get(), env, outParam, visiting)) {
                    return true;
                }
            }
            return false;
        };

        auto isMemScopeCallAst = [&](const AstExpr* callAst) -> bool {
            if (callAst == nullptr || callAst->kind != AstExpr::Kind::Call || callAst->callee == nullptr) {
                return false;
            }
            if (callAst->callee->kind == AstExpr::Kind::Ident) {
                return callAst->callee->name == "memScope";
            }
            return callAst->callee->kind == AstExpr::Kind::MemberAccess && callAst->callee->name == "memScope";
        };

        auto scan = [&](auto& self, const AstExpr* e, const TemplatePinEnv& env, bool inMemScopeLam, const AstTypeName* activeExpectedType) -> void {
            if (e == nullptr) {
                return;
            }
            TemplatePinEnv curEnv = env;
            if (e->kind == AstExpr::Kind::Lambda) {
                for (const auto& lp : e->lambdaParams) {
                    if (lp.isDestructure) {
                        for (const auto& di : lp.destructureItems) {
                            if (!di.isWildcard && !di.name.empty()) {
                                if (di.hasTypeAnnot) {
                                    curEnv.declTypes[di.name] = &di.typeAnnot;
                                } else {
                                    curEnv.declTypes.erase(di.name);
                                }
                                curEnv.initExprs.erase(di.name);
                            }
                        }
                    } else if (!lp.name.empty()) {
                        if (lp.hasTypeAnnot) {
                            curEnv.declTypes[lp.name] = &lp.typeAnnot;
                        } else {
                            curEnv.declTypes.erase(lp.name);
                        }
                        curEnv.initExprs.erase(lp.name);
                    }
                }
            }
            if (e->kind == AstExpr::Kind::Call && e->callee != nullptr) {
                std::string mName;
                const AstExpr* recvAst = nullptr;
                if (e->callee->kind == AstExpr::Kind::Ident) {
                    mName = e->callee->name;
                } else if (e->callee->kind == AstExpr::Kind::MemberAccess || e->callee->kind == AstExpr::Kind::SafeMemberAccess) {
                    mName = e->callee->name;
                    recvAst = e->callee->object.get();
                }
                if ((mName == "pin" || mName == "pinValue") && isMemScopeNamedExpr(recvAst, curEnv, inMemScopeLam, mName, false)) {
                    std::string badTp;
                    bool bad = false;
                    for (const auto& ta : e->callTypeArgs) {
                        if (astTypeMentionsTypeParam(ta, pset, badTp)) {
                            bad = true;
                            break;
                        }
                    }
                    if (!bad) {
                        std::unordered_set<const AstExpr*> visiting;
                        for (const auto& ca : e->callArgs) {
                            if (exprMentionsTypeParam(exprMentionsTypeParam, ca.value.get(), curEnv, badTp, visiting)) {
                                bad = true;
                                break;
                            }
                        }
                    }
                    if (bad) {
                        diagError(file, e->loc, "cannot call 'std.ffi.MemScope." + mName + "' with unconstrained type parameter '" + badTp + "' in generic template");
                    }
                }
            } else if (e->kind == AstExpr::Kind::FuncRef && (e->name == "pin" || e->name == "pinValue")) {
                const AstExpr* targetObj = e->hasQualifier ? e->object.get() : nullptr;
                if (isMemScopeNamedExpr(targetObj, curEnv, inMemScopeLam, e->name, e->hasQualifier)) {
                    std::string badTp;
                    if (activeExpectedType == nullptr) {
                        diagError(file, e->loc, "cannot create reference to 'std.ffi.MemScope." + e->name + "' inside generic template without an explicit external-compatible function type");
                    } else if (astTypeMentionsTypeParam(*activeExpectedType, pset, badTp)) {
                        diagError(file, e->loc, "cannot create reference to 'std.ffi.MemScope." + e->name + "' with unconstrained type parameter '" + badTp + "' in generic template");
                    }
                }
            } else if (e->kind == AstExpr::Kind::Return && e->returnValue != nullptr) {
                self(self, e->returnValue.get(), curEnv, inMemScopeLam, retTypeAnnot);
                return;
            }

            if (e->kind == AstExpr::Kind::Call && isMemScopeCallAst(e)) {
                self(self, e->object.get(), curEnv, inMemScopeLam, nullptr);
                self(self, e->callee.get(), curEnv, inMemScopeLam, nullptr);
                for (const auto& ca : e->callArgs) {
                    bool argIsLam = (ca.value && ca.value->kind == AstExpr::Kind::Lambda);
                    self(self, ca.value.get(), curEnv, argIsLam ? true : inMemScopeLam, nullptr);
                }
                self(self, e->trailingLambda.get(), curEnv, true, activeExpectedType);
                return;
            }

            self(self, e->object.get(), curEnv, inMemScopeLam, nullptr);
            self(self, e->indexExpr.get(), curEnv, inMemScopeLam, nullptr);
            for (const auto& ia : e->indexArgs) {
                self(self, ia.get(), curEnv, inMemScopeLam, nullptr);
            }
            if (e->kind == AstExpr::Kind::TypeCast) {
                self(self, e->operand.get(), curEnv, inMemScopeLam, &e->targetType);
            } else {
                self(self, e->operand.get(), curEnv, inMemScopeLam, nullptr);
            }
            self(self, e->lhs.get(), curEnv, inMemScopeLam, nullptr);
            self(self, e->rhs.get(), curEnv, inMemScopeLam, nullptr);
            self(self, e->callee.get(), curEnv, inMemScopeLam, nullptr);
            for (const auto& ca : e->callArgs) {
                self(self, ca.value.get(), curEnv, inMemScopeLam, nullptr);
            }
            self(self, e->trailingLambda.get(), curEnv, inMemScopeLam, nullptr);
            self(self, e->lambdaBody.get(), curEnv, inMemScopeLam, activeExpectedType);
            self(self, e->cond.get(), curEnv, inMemScopeLam, nullptr);
            self(self, e->thenBranch.get(), curEnv, inMemScopeLam, activeExpectedType);
            self(self, e->elseBranch.get(), curEnv, inMemScopeLam, activeExpectedType);
            self(self, e->whenSubject.get(), curEnv, inMemScopeLam, nullptr);
            for (const auto& we : e->whenEntries) {
                for (const auto& wc : we.conditions) {
                    self(self, wc.expr.get(), curEnv, inMemScopeLam, nullptr);
                }
                self(self, we.body.get(), curEnv, inMemScopeLam, activeExpectedType);
            }
            for (const auto& s : e->stmts) {
                if (!s) {
                    continue;
                }
                if (s->kind == AstStmt::Kind::VarDecl) {
                    const AstTypeName* vt = s->hasTypeAnnot ? &s->typeAnnot : nullptr;
                    self(self, s->initExpr.get(), curEnv, inMemScopeLam, vt);
                    if (s->hasTypeAnnot) {
                        curEnv.declTypes[s->varName] = &s->typeAnnot;
                        curEnv.initExprs.erase(s->varName);
                    } else if (s->initExpr) {
                        curEnv.initExprs[s->varName] = s->initExpr.get();
                    }
                    continue;
                }
                if (s->kind == AstStmt::Kind::Assign && s->target && s->target->kind == AstExpr::Kind::Ident) {
                    const AstTypeName* lt = curEnv.declTypes.count(s->target->name) ? curEnv.declTypes.at(s->target->name) : nullptr;
                    self(self, s->value.get(), curEnv, inMemScopeLam, lt);
                    if (lt == nullptr && s->value) {
                        curEnv.initExprs[s->target->name] = s->value.get();
                    }
                    continue;
                }
                self(self, s->initExpr.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->delegateExpr.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->target.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->value.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->cond.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->body.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->iterable.get(), curEnv, inMemScopeLam, nullptr);
                self(self, s->expr.get(), curEnv, inMemScopeLam, activeExpectedType);
                if (s->localFunc && s->localFunc->body) {
                    TemplatePinEnv lenv = curEnv;
                    for (const auto& lp : s->localFunc->params) {
                        lenv.declTypes[lp.name] = &lp.type;
                        lenv.initExprs.erase(lp.name);
                    }
                    const AstTypeName* lret = s->localFunc->hasReturnType ? &s->localFunc->returnType : nullptr;
                    self(self, s->localFunc->body.get(), lenv, false, lret);
                }
            }
            self(self, e->tailExpr.get(), curEnv, inMemScopeLam, activeExpectedType);
            self(self, e->returnValue.get(), curEnv, inMemScopeLam, retTypeAnnot);
            for (const auto& te : e->templateExprs) {
                self(self, te.get(), curEnv, inMemScopeLam, nullptr);
            }
        };
        scan(scan, root, baseEnv, false, retTypeAnnot);
    };

    // 1. 校验每个泛型类型模板体内的 zeroed / MemScope.pin / NativeCallback 约束
    auto resolveStdFfiCbAliasInFile = [&](const std::string& ident, const std::string& file, std::string& outRealName) -> bool {
        const FileScope* fs = fileScopeByPath(file);
        if (fs != nullptr) {
            auto exIt = fs->exactImports.find(ident);
            if (exIt != fs->exactImports.end()) {
                if (exIt->second.first == "std.ffi" && (exIt->second.second == "nativeCallback" || exIt->second.second == "tryNativeCallback")) {
                    outRealName = exIt->second.second;
                    return true;
                }
                return false;
            }
            bool hasWildcard = (fs->namespaceName == "std.ffi");
            for (const auto& w : fs->wildcardImports) {
                if (w == "std.ffi") {
                    hasWildcard = true;
                    break;
                }
            }
            if (hasWildcard && (ident == "nativeCallback" || ident == "tryNativeCallback")) {
                if (fs->moduleName != "std") {
                    // 若本模块自己定义了同名泛型/非泛型函数且未从 std.ffi 精确导入，检查当前模块是否覆盖
                    if (auto git = m_genericFuncs.find(ident); git != m_genericFuncs.end()) {
                        for (const auto& cand : git->second) {
                            if (!cand.isDep && cand.ownerModule == fs->moduleName && (cand.ownerNamespace == fs->namespaceName || cand.ownerFileId == fs->fileId)) {
                                return false;
                            }
                        }
                    }
                }
                outRealName = ident;
                return true;
            }
        }
        return false;
    };

    auto isStdFfiNativeCallbackTypeNameInFile = [&](const std::string& typeName, const std::string& file) -> bool {
        if (typeName == "std.ffi.NativeCallback") {
            return true;
        }
        const FileScope* fs = fileScopeByPath(file);
        if (fs == nullptr) {
            return false;
        }
        auto exIt = fs->exactImports.find(typeName);
        if (exIt != fs->exactImports.end()) {
            return exIt->second.first == "std.ffi" && exIt->second.second == "NativeCallback";
        }
        if (typeName != "NativeCallback") {
            return false;
        }
        if (fs->namespaceName == "std.ffi") {
            return fs->moduleName == "std";
        }
        for (const auto& w : fs->wildcardImports) {
            if (w == "std.ffi") {
                return true;
            }
        }
        return false;
    };

    auto checkTemplateNativeCallbackTypeAnnot = [&](auto& self, const AstTypeName* tn, const std::unordered_set<std::string>& pset, const std::string& file, const SourceLoc& fallbackLoc) -> void {
        if (tn == nullptr || pset.empty()) {
            return;
        }
        if (tn->isFuncType) {
            self(self, tn->receiverType.get(), pset, file, tn->loc.line > 0 ? tn->loc : fallbackLoc);
            for (const auto& p : tn->funcParamTypes) {
                self(self, &p, pset, file, p.loc.line > 0 ? p.loc : fallbackLoc);
            }
            self(self, tn->funcReturnType.get(), pset, file, tn->loc.line > 0 ? tn->loc : fallbackLoc);
            return;
        }
        if (!tn->typeArgs.empty() && isStdFfiNativeCallbackTypeNameInFile(tn->name, file)) {
            std::string badTp;
            for (const auto& ta : tn->typeArgs) {
                if (astTypeMentionsTypeParam(ta, pset, badTp)) {
                    diagError(file, tn->loc.line > 0 ? tn->loc : fallbackLoc, "cannot instantiate 'std.ffi.NativeCallback' with unconstrained type parameter '" + badTp + "' in generic template");
                    break;
                }
            }
        }
        for (const auto& ta : tn->typeArgs) {
            self(self, &ta, pset, file, ta.loc.line > 0 ? ta.loc : fallbackLoc);
        }
    };

    auto checkTemplateNativeCallbackExpr = [&](const AstExpr* root, const std::unordered_set<std::string>& pset, const std::string& file, const TemplatePinEnv& baseEnv, const AstTypeName* retTypeAnnot) {
        if (root == nullptr || pset.empty()) {
            return;
        }
        auto cbExprMentionsTypeParam = [&](auto& self, const AstExpr* e, const TemplatePinEnv& env, std::string& outParam, std::unordered_set<const AstExpr*>& visiting) -> bool {
            if (e == nullptr || !visiting.insert(e).second) {
                return false;
            }
            for (const auto& ta : e->callTypeArgs) {
                if (astTypeMentionsTypeParam(ta, pset, outParam)) {
                    return true;
                }
            }
            for (const auto& ta : e->funcRefTypeArgs) {
                if (astTypeMentionsTypeParam(ta, pset, outParam)) {
                    return true;
                }
            }
            if (e->kind == AstExpr::Kind::TypeCast || e->kind == AstExpr::Kind::TypeCheck) {
                if (astTypeMentionsTypeParam(e->targetType, pset, outParam)) {
                    return true;
                }
            }
            if (e->kind == AstExpr::Kind::Lambda) {
                for (const auto& lp : e->lambdaParams) {
                    if (lp.isDestructure) {
                        for (const auto& di : lp.destructureItems) {
                            if (di.hasTypeAnnot && astTypeMentionsTypeParam(di.typeAnnot, pset, outParam)) {
                                return true;
                            }
                        }
                    } else if (lp.hasTypeAnnot && astTypeMentionsTypeParam(lp.typeAnnot, pset, outParam)) {
                        return true;
                    }
                }
                if (self(self, e->lambdaBody.get(), env, outParam, visiting)) {
                    return true;
                }
            }
            if (e->kind == AstExpr::Kind::Ident) {
                if (auto dit = env.declTypes.find(e->name); dit != env.declTypes.end()) {
                    if (astTypeMentionsTypeParam(*dit->second, pset, outParam)) {
                        return true;
                    }
                }
                if (auto iit = env.initExprs.find(e->name); iit != env.initExprs.end()) {
                    if (self(self, iit->second, env, outParam, visiting)) {
                        return true;
                    }
                }
            }
            if (self(self, e->object.get(), env, outParam, visiting) || self(self, e->operand.get(), env, outParam, visiting) || self(self, e->lhs.get(), env, outParam, visiting) || self(self, e->rhs.get(), env, outParam, visiting) ||
                self(self, e->trailingLambda.get(), env, outParam, visiting) || self(self, e->tailExpr.get(), env, outParam, visiting) || self(self, e->returnValue.get(), env, outParam, visiting) ||
                self(self, e->cond.get(), env, outParam, visiting) || self(self, e->thenBranch.get(), env, outParam, visiting) || self(self, e->elseBranch.get(), env, outParam, visiting)) {
                return true;
            }
            for (const auto& ca : e->callArgs) {
                if (self(self, ca.value.get(), env, outParam, visiting)) {
                    return true;
                }
            }
            for (const auto& s : e->stmts) {
                if (!s) {
                    continue;
                }
                if (s->hasTypeAnnot && astTypeMentionsTypeParam(s->typeAnnot, pset, outParam)) {
                    return true;
                }
                if (self(self, s->initExpr.get(), env, outParam, visiting) || self(self, s->value.get(), env, outParam, visiting) || self(self, s->expr.get(), env, outParam, visiting) || self(self, s->body.get(), env, outParam, visiting)) {
                    return true;
                }
            }
            return false;
        };

        auto scan = [&](auto& self, const AstExpr* e, const TemplatePinEnv& env, const AstTypeName* activeExpectedType) -> void {
            if (e == nullptr) {
                return;
            }
            TemplatePinEnv curEnv = env;
            if (e->kind == AstExpr::Kind::Lambda) {
                for (const auto& lp : e->lambdaParams) {
                    if (lp.isDestructure) {
                        for (const auto& di : lp.destructureItems) {
                            if (di.hasTypeAnnot) {
                                checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &di.typeAnnot, pset, file, di.loc);
                            }
                            if (!di.isWildcard && !di.name.empty()) {
                                if (di.hasTypeAnnot) {
                                    curEnv.declTypes[di.name] = &di.typeAnnot;
                                } else {
                                    curEnv.declTypes.erase(di.name);
                                }
                                curEnv.initExprs.erase(di.name);
                            }
                        }
                    } else {
                        if (lp.hasTypeAnnot) {
                            checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &lp.typeAnnot, pset, file, lp.loc);
                        }
                        if (!lp.name.empty()) {
                            if (lp.hasTypeAnnot) {
                                curEnv.declTypes[lp.name] = &lp.typeAnnot;
                            } else {
                                curEnv.declTypes.erase(lp.name);
                            }
                            curEnv.initExprs.erase(lp.name);
                        }
                    }
                }
            }
            for (const auto& ta : e->callTypeArgs) {
                checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &ta, pset, file, ta.loc);
            }
            for (const auto& ta : e->funcRefTypeArgs) {
                checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &ta, pset, file, ta.loc);
            }
            if (e->kind == AstExpr::Kind::TypeCast || e->kind == AstExpr::Kind::TypeCheck) {
                checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &e->targetType, pset, file, e->loc);
            }
            if (e->kind == AstExpr::Kind::Call && e->callee != nullptr && e->callee->kind == AstExpr::Kind::Ident) {
                std::string realCbName;
                if (resolveStdFfiCbAliasInFile(e->callee->name, file, realCbName)) {
                    std::string badTp;
                    bool bad = false;
                    for (const auto& ta : e->callTypeArgs) {
                        if (astTypeMentionsTypeParam(ta, pset, badTp)) {
                            bad = true;
                            break;
                        }
                    }
                    if (!bad && e->callTypeArgs.empty() && activeExpectedType != nullptr && astTypeMentionsTypeParam(*activeExpectedType, pset, badTp)) {
                        bad = true;
                    }
                    if (!bad) {
                        std::unordered_set<const AstExpr*> visiting;
                        for (const auto& ca : e->callArgs) {
                            if (cbExprMentionsTypeParam(cbExprMentionsTypeParam, ca.value.get(), curEnv, badTp, visiting)) {
                                bad = true;
                                break;
                            }
                        }
                        if (!bad && cbExprMentionsTypeParam(cbExprMentionsTypeParam, e->trailingLambda.get(), curEnv, badTp, visiting)) {
                            bad = true;
                        }
                    }
                    if (bad) {
                        diagError(file, e->loc, "cannot call 'std.ffi." + realCbName + "' with unconstrained type parameter '" + badTp + "' in generic template");
                    }
                }
            } else if (e->kind == AstExpr::Kind::FuncRef && !e->hasQualifier) {
                std::string realCbName;
                if (resolveStdFfiCbAliasInFile(e->name, file, realCbName)) {
                    std::string badTp;
                    if (activeExpectedType == nullptr) {
                        diagError(file, e->loc, "cannot create reference to 'std.ffi." + realCbName + "' inside generic template without an explicit external-compatible function type");
                    } else if (astTypeMentionsTypeParam(*activeExpectedType, pset, badTp)) {
                        diagError(file, e->loc, "cannot create reference to 'std.ffi." + realCbName + "' with unconstrained type parameter '" + badTp + "' in generic template");
                    }
                }
            } else if (e->kind == AstExpr::Kind::Return && e->returnValue != nullptr) {
                self(self, e->returnValue.get(), curEnv, retTypeAnnot);
                return;
            }

            self(self, e->object.get(), curEnv, nullptr);
            self(self, e->indexExpr.get(), curEnv, nullptr);
            for (const auto& ia : e->indexArgs) {
                self(self, ia.get(), curEnv, nullptr);
            }
            if (e->kind == AstExpr::Kind::TypeCast) {
                self(self, e->operand.get(), curEnv, &e->targetType);
            } else {
                self(self, e->operand.get(), curEnv, nullptr);
            }
            self(self, e->lhs.get(), curEnv, nullptr);
            self(self, e->rhs.get(), curEnv, nullptr);
            self(self, e->callee.get(), curEnv, nullptr);
            for (const auto& ca : e->callArgs) {
                self(self, ca.value.get(), curEnv, nullptr);
            }
            self(self, e->trailingLambda.get(), curEnv, nullptr);
            self(self, e->lambdaBody.get(), curEnv, activeExpectedType);
            self(self, e->cond.get(), curEnv, nullptr);
            self(self, e->thenBranch.get(), curEnv, activeExpectedType);
            self(self, e->elseBranch.get(), curEnv, activeExpectedType);
            self(self, e->whenSubject.get(), curEnv, nullptr);
            for (const auto& we : e->whenEntries) {
                for (const auto& wc : we.conditions) {
                    if (wc.kind == AstWhenCondition::Kind::IsType || wc.kind == AstWhenCondition::Kind::NotIsType) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &wc.typeAnnot, pset, file, wc.loc);
                    }
                    self(self, wc.expr.get(), curEnv, nullptr);
                }
                self(self, we.body.get(), curEnv, activeExpectedType);
            }
            for (const auto& s : e->stmts) {
                if (!s) {
                    continue;
                }
                if (s->kind == AstStmt::Kind::VarDecl) {
                    const AstTypeName* vt = s->hasTypeAnnot ? &s->typeAnnot : nullptr;
                    if (vt != nullptr) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, vt, pset, file, s->loc);
                    }
                    self(self, s->initExpr.get(), curEnv, vt);
                    self(self, s->delegateExpr.get(), curEnv, nullptr);
                    if (!s->varName.empty()) {
                        if (s->hasTypeAnnot) {
                            curEnv.declTypes[s->varName] = &s->typeAnnot;
                            curEnv.initExprs.erase(s->varName);
                        } else {
                            curEnv.declTypes.erase(s->varName);
                            if (s->initExpr) {
                                curEnv.initExprs[s->varName] = s->initExpr.get();
                            }
                        }
                    }
                    continue;
                }
                if (s->kind == AstStmt::Kind::Assign && s->assignOp == AssignOp::Assign && s->target && s->target->kind == AstExpr::Kind::Ident) {
                    auto dit = curEnv.declTypes.find(s->target->name);
                    const AstTypeName* lt = (dit != curEnv.declTypes.end()) ? dit->second : nullptr;
                    self(self, s->value.get(), curEnv, lt);
                    continue;
                }
                self(self, s->initExpr.get(), curEnv, nullptr);
                self(self, s->delegateExpr.get(), curEnv, nullptr);
                self(self, s->target.get(), curEnv, nullptr);
                self(self, s->value.get(), curEnv, nullptr);
                self(self, s->cond.get(), curEnv, nullptr);
                self(self, s->body.get(), curEnv, nullptr);
                self(self, s->iterable.get(), curEnv, nullptr);
                self(self, s->expr.get(), curEnv, activeExpectedType);
                if (s->localFunc) {
                    std::unordered_set<std::string> lpset = pset;
                    for (const auto& ltp : s->localFunc->typeParams) {
                        lpset.insert(ltp.name);
                    }
                    for (const auto& lp : s->localFunc->params) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &lp.type, lpset, file, lp.loc);
                    }
                    if (s->localFunc->hasReturnType) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &s->localFunc->returnType, lpset, file, s->localFunc->loc);
                    }
                    self(self, s->localFunc->body.get(), curEnv, s->localFunc->hasReturnType ? &s->localFunc->returnType : nullptr);
                }
            }
            self(self, e->tailExpr.get(), curEnv, activeExpectedType);
            self(self, e->returnValue.get(), curEnv, retTypeAnnot);
            for (const auto& te : e->templateExprs) {
                self(self, te.get(), curEnv, nullptr);
            }
        };
        scan(scan, root, baseEnv, retTypeAnnot);
    };

    for (auto& kv : m_genericTypes) {
        for (auto& tmpl : kv.second) {
            const auto& decl = *tmpl.astDecl;
            tmpl.paramNeedsRuntimeType.assign(decl.typeParams.size(), false);
            std::unordered_set<std::string> pset;
            for (const auto& tp : decl.typeParams) {
                pset.insert(tp.name);
            }
            if (!tmpl.isDep && !(tmpl.ownerModule == "std" && tmpl.ownerNamespace == "std.ffi" && tmpl.name == "NativeCallback")) {
                TemplatePinEnv typeEnv;
                for (const auto& pp : decl.primaryParams) {
                    typeEnv.declTypes[pp.name] = &pp.type;
                    checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &pp.type, pset, tmpl.sourceFile, pp.loc);
                }
                for (const auto& bf : decl.bodyFields) {
                    if (bf.hasTypeAnnot) {
                        typeEnv.declTypes[bf.name] = &bf.typeAnnot;
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &bf.typeAnnot, pset, tmpl.sourceFile, bf.loc);
                    } else if (bf.initExpr) {
                        typeEnv.initExprs[bf.name] = bf.initExpr.get();
                    }
                }
                for (const auto& ib : decl.initBlocks) {
                    checkTemplateZeroInit(ib.get(), pset, tmpl.sourceFile, nullptr);
                    checkTemplateMemScopePin(ib.get(), pset, tmpl.sourceFile, typeEnv, nullptr);
                    checkTemplateNativeCallbackExpr(ib.get(), pset, tmpl.sourceFile, typeEnv, nullptr);
                }
                for (const auto& bf : decl.bodyFields) {
                    const AstTypeName* fRet = bf.hasTypeAnnot ? &bf.typeAnnot : nullptr;
                    checkTemplateZeroInit(bf.initExpr.get(), pset, tmpl.sourceFile, fRet);
                    checkTemplateMemScopePin(bf.initExpr.get(), pset, tmpl.sourceFile, typeEnv, fRet);
                    checkTemplateNativeCallbackExpr(bf.initExpr.get(), pset, tmpl.sourceFile, typeEnv, fRet);
                    if (bf.getter.present) {
                        checkTemplateZeroInit(bf.getter.body.get(), pset, tmpl.sourceFile, fRet);
                        checkTemplateMemScopePin(bf.getter.body.get(), pset, tmpl.sourceFile, typeEnv, fRet);
                        checkTemplateNativeCallbackExpr(bf.getter.body.get(), pset, tmpl.sourceFile, typeEnv, fRet);
                    }
                    if (bf.setter.present) {
                        checkTemplateZeroInit(bf.setter.body.get(), pset, tmpl.sourceFile, nullptr);
                        checkTemplateMemScopePin(bf.setter.body.get(), pset, tmpl.sourceFile, typeEnv, nullptr);
                        checkTemplateNativeCallbackExpr(bf.setter.body.get(), pset, tmpl.sourceFile, typeEnv, nullptr);
                    }
                }
                for (const auto& sc : decl.secondaryCtors) {
                    TemplatePinEnv cenv = typeEnv;
                    for (const auto& cp : sc.params) {
                        cenv.declTypes[cp.name] = &cp.type;
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &cp.type, pset, tmpl.sourceFile, cp.loc);
                    }
                    checkTemplateZeroInit(sc.body.get(), pset, tmpl.sourceFile, nullptr);
                    checkTemplateMemScopePin(sc.body.get(), pset, tmpl.sourceFile, cenv, nullptr);
                    checkTemplateNativeCallbackExpr(sc.body.get(), pset, tmpl.sourceFile, cenv, nullptr);
                }
                for (const auto& m : decl.methods) {
                    std::unordered_set<std::string> mpset = pset;
                    for (const auto& mtp : m.typeParams) {
                        mpset.insert(mtp.name);
                    }
                    const AstTypeName* mRet = m.hasReturnType ? &m.returnType : nullptr;
                    if (mRet != nullptr) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, mRet, mpset, tmpl.sourceFile, m.loc);
                    }
                    TemplatePinEnv menv = typeEnv;
                    for (const auto& mp : m.params) {
                        menv.declTypes[mp.name] = &mp.type;
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &mp.type, mpset, tmpl.sourceFile, mp.loc);
                    }
                    checkTemplateZeroInit(m.body.get(), mpset, tmpl.sourceFile, mRet);
                    checkTemplateMemScopePin(m.body.get(), mpset, tmpl.sourceFile, menv, mRet);
                    checkTemplateNativeCallbackExpr(m.body.get(), mpset, tmpl.sourceFile, menv, mRet);
                }
            }
        }
    }

    // 2. 校验每个泛型函数与泛型扩展函数模板体内的 zeroed / MemScope.pin / NativeCallback 约束
    auto scanFuncMap = [&](std::unordered_map<std::string, std::vector<GenericFuncTemplate>>& fmap) {
        for (auto& kv : fmap) {
            for (auto& tmpl : kv.second) {
                const auto& decl = *tmpl.astDecl;
                bool forceSpecCb = isStdFfiNativeCallbackFunc(tmpl);
                tmpl.paramNeedsRuntimeType.assign(decl.typeParams.size(), forceSpecCb);
                tmpl.paramNeedsWitness.assign(decl.typeParams.size(), false);
                if (forceSpecCb) {
                    m_declParamForceSpecialize[tmpl.astDecl].assign(decl.typeParams.size(), true);
                }
                if (m_logical && m_logical->replacedBodies.contains(&decl))
                    continue;
                std::unordered_set<std::string> pset;
                for (const auto& tp : decl.typeParams) {
                    pset.insert(tp.name);
                }
                if (!tmpl.isDep && !forceSpecCb) {
                    if (decl.hasReceiver) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &decl.receiverType, pset, tmpl.sourceFile, decl.loc);
                    }
                    for (const auto& fp : decl.params) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &fp.type, pset, tmpl.sourceFile, fp.loc);
                    }
                    if (decl.hasReturnType) {
                        checkTemplateNativeCallbackTypeAnnot(checkTemplateNativeCallbackTypeAnnot, &decl.returnType, pset, tmpl.sourceFile, decl.loc);
                    }
                    if (decl.body != nullptr) {
                        const AstTypeName* fRet = decl.hasReturnType ? &decl.returnType : nullptr;
                        checkTemplateZeroInit(decl.body.get(), pset, tmpl.sourceFile, fRet);
                        TemplatePinEnv fenv;
                        if (decl.hasReceiver) {
                            fenv.declTypes["this"] = &decl.receiverType;
                        }
                        for (const auto& fp : decl.params) {
                            fenv.declTypes[fp.name] = &fp.type;
                        }
                        checkTemplateMemScopePin(decl.body.get(), pset, tmpl.sourceFile, fenv, fRet);
                        checkTemplateNativeCallbackExpr(decl.body.get(), pset, tmpl.sourceFile, fenv, fRet);
                    }
                }
            }
        }
    };
    scanFuncMap(m_genericFuncs);
    scanFuncMap(m_genericExtFuncs);
    for (auto& [tid, smeta] : m_structs) {
        (void)tid;
        scanFuncMap(smeta.genericMethods);
    }
}

HirGenericArgBinding TypeChecker::classifySymbolicType(TypeId tid) const {
    HirGenericArgBinding out;
    if (!m_types.isValid(tid)) {
        return out;
    }
    auto collectMasks = [&](auto& self, TypeId cur) -> void {
        if (!m_types.isValid(cur)) {
            return;
        }
        TypeId base = m_types.unwrapNullable(cur);
        if (auto fit = m_demandFuncParamIndex.find(base); fit != m_demandFuncParamIndex.end()) {
            if (fit->second < 64u) {
                out.mentionedCallerParamMask |= (1ULL << fit->second);
            }
        }
        if (auto oit = m_demandOwnerParamIndex.find(base); oit != m_demandOwnerParamIndex.end()) {
            if (oit->second < 64u) {
                out.mentionedOwnerParamMask |= (1ULL << oit->second);
            }
        }
        const TypeInfo& ti = m_types.get(base);
        if (m_types.isValid(ti.elemType)) {
            self(self, ti.elemType);
        }
        for (TypeId ga : ti.genericDisplayArgs) {
            self(self, ga);
        }
        for (TypeId pt : ti.funcParamTypes) {
            self(self, pt);
        }
        if (m_types.isValid(ti.funcReturnType)) {
            self(self, ti.funcReturnType);
        }
    };
    collectMasks(collectMasks, tid);
    bool nul = m_types.isNullable(tid);
    TypeId base = m_types.unwrapNullable(tid);
    if (auto fit = m_demandFuncParamIndex.find(base); fit != m_demandFuncParamIndex.end()) {
        out.callerTypeParamIndex = static_cast<int32_t>(fit->second);
        out.derivedNullable = nul;
        out.isCompound = false;
    } else if (out.mentionedCallerParamMask != 0ULL) {
        out.callerTypeParamIndex = -1;
        out.isCompound = true;
    }
    return out;
}

HirGenericArgBinding TypeChecker::classifyCurrentFuncTypeName(const AstTypeName& tn) const {
    HirGenericArgBinding out;
    if (m_state.currentFuncTypeParams.empty()) {
        return out;
    }
    auto collectAst = [&](auto& self, const AstTypeName& cur) -> void {
        if (cur.isFuncType) {
            if (cur.receiverType) {
                self(self, *cur.receiverType);
            }
            for (const auto& fp : cur.funcParamTypes) {
                self(self, fp);
            }
            if (cur.funcReturnType) {
                self(self, *cur.funcReturnType);
            }
            return;
        }
        if (cur.typeArgs.empty()) {
            if (auto it = m_state.currentFuncTypeParams.find(cur.name); it != m_state.currentFuncTypeParams.end()) {
                if (it->second < 64u) {
                    out.mentionedCallerParamMask |= (1ULL << it->second);
                }
            }
            return;
        }
        for (const auto& ta : cur.typeArgs) {
            self(self, ta);
        }
    };
    collectAst(collectAst, tn);
    if (!tn.isFuncType && tn.typeArgs.empty()) {
        if (auto it = m_state.currentFuncTypeParams.find(tn.name); it != m_state.currentFuncTypeParams.end()) {
            out.callerTypeParamIndex = static_cast<int32_t>(it->second);
            out.derivedNullable = tn.isNullable;
            out.isCompound = false;
            return out;
        }
    }
    if (out.mentionedCallerParamMask != 0ULL) {
        out.isCompound = true;
    }
    return out;
}

std::vector<HirGenericArgBinding> TypeChecker::buildCallArgBindings(const AstExpr& expr, const std::vector<TypeId>& resolvedArgs, const std::vector<AstTypeName>& explicitTypeArgs) const {
    if (m_collectDemandBindings) {
        std::vector<HirGenericArgBinding> res;
        res.reserve(resolvedArgs.size());
        for (TypeId tid : resolvedArgs) {
            res.push_back(classifySymbolicType(tid));
        }
        return res;
    }
    if (auto it = m_symCallArgBindings.find(&expr); it != m_symCallArgBindings.end() && it->second.size() == resolvedArgs.size()) {
        return it->second;
    }
    std::vector<HirGenericArgBinding> res(resolvedArgs.size());
    if (!m_state.currentFuncTypeParams.empty() && explicitTypeArgs.size() == resolvedArgs.size()) {
        for (size_t i = 0; i < explicitTypeArgs.size(); ++i) {
            res[i] = classifyCurrentFuncTypeName(explicitTypeArgs[i]);
        }
    }
    return res;
}

void TypeChecker::analyzeBoundGenericRuntimeDemands(const std::vector<ModuleFileInput>& files) {
    // 定义方已绑定的需求随 yklib 发布。未携带完整结果的声明才需要在本次检查中重新探测
    auto& funcNeedsWitness = m_declParamNeedsWitness;
    auto& funcForceSpec = m_declParamForceSpecialize;
    auto& typeNeedsRt = m_typeDeclParamNeedsRuntime;
    auto seed = [](auto& table, const auto* decl, const auto& flags) {
        const size_t count = decl->typeParams.size();
        auto [it, inserted] = table.try_emplace(decl, count, false);
        if (inserted && flags.size() == count)
            for (size_t i = 0; i < count; ++i)
                it->second[i] = flags[i] != 0u;
        return flags.size() == count;
    };
    auto ensureFuncVectors = [&](const AstFuncDecl* d) {
        if (!d || d->typeParams.empty())
            return true;
        bool force = seed(funcForceSpec, d, d->precomputedForceSpecialize);
        bool witness = seed(funcNeedsWitness, d, d->precomputedNeedsWitness);
        return force && witness;
    };
    auto ensureTypeVectors = [&](const AstTypeDecl* d) {
        if (!d)
            return true;
        bool complete = seed(typeNeedsRt, d, d->precomputedNeedsRuntimeType);
        for (const auto& method : d->methods)
            complete &= ensureFuncVectors(&method);
        return complete;
    };
    bool needsScan = false;
    for (const auto& [name, list] : m_genericTypes)
        for (const auto& gt : list)
            needsScan |= !ensureTypeVectors(gt.astDecl);
    auto seedFuncGroups = [&](const auto& groups) {
        for (const auto& [name, list] : groups)
            for (const auto& gf : list)
                needsScan |= !ensureFuncVectors(gf.astDecl);
    };
    seedFuncGroups(m_genericFuncs);
    seedFuncGroups(m_genericExtFuncs);
    for (const auto& [tid, smeta] : m_structs)
        seedFuncGroups(smeta.genericMethods);

    auto applyCachedFlags = [&]() {
        for (auto& [name, list] : m_genericTypes) {
            (void)name;
            for (auto& gt : list) {
                if (gt.astDecl == nullptr) {
                    continue;
                }
                if (auto it = m_typeDeclParamNeedsRuntime.find(gt.astDecl); it != m_typeDeclParamNeedsRuntime.end()) {
                    gt.paramNeedsRuntimeType = it->second;
                } else {
                    gt.paramNeedsRuntimeType.assign(gt.astDecl->typeParams.size(), false);
                }
            }
        }
        auto applyFuncGroups = [&](std::unordered_map<std::string, std::vector<GenericFuncTemplate>>& fmap) {
            for (auto& [name, list] : fmap) {
                (void)name;
                for (auto& gf : list) {
                    if (gf.astDecl == nullptr) {
                        continue;
                    }
                    if (isStdFfiNativeCallbackFunc(gf)) {
                        m_declParamForceSpecialize[gf.astDecl].assign(gf.astDecl->typeParams.size(), true);
                        gf.paramNeedsRuntimeType.assign(gf.astDecl->typeParams.size(), true);
                        gf.paramNeedsWitness.assign(gf.astDecl->typeParams.size(), false);
                        continue;
                    }
                    if (auto fsIt = m_declParamForceSpecialize.find(gf.astDecl); fsIt != m_declParamForceSpecialize.end()) {
                        gf.paramNeedsRuntimeType = fsIt->second;
                    } else {
                        gf.paramNeedsRuntimeType.assign(gf.astDecl->typeParams.size(), false);
                    }
                    if (auto pwIt = m_declParamNeedsWitness.find(gf.astDecl); pwIt != m_declParamNeedsWitness.end()) {
                        gf.paramNeedsWitness = pwIt->second;
                    } else {
                        gf.paramNeedsWitness.assign(gf.astDecl->typeParams.size(), false);
                    }
                }
            }
        };
        applyFuncGroups(m_genericFuncs);
        applyFuncGroups(m_genericExtFuncs);
        for (auto& [tid, smeta] : m_structs) {
            (void)tid;
            applyFuncGroups(smeta.genericMethods);
        }
    };

    if (m_analyzingDemands || m_probingShared || !needsScan) {
        applyCachedFlags();
        return;
    }

    // 在隔离符号化检查器中完成重载决议、扩展绑定与插件改写，建立绑定后调用图（B8-1 第 2 点）
    DiagnosticEngine scratchDiag(m_sourceFile);
    TypeChecker trial(m_moduleName, m_sourceFile, scratchDiag);
    trial.m_analyzingDemands = true;
    trial.m_templatesOnly = true;
    trial.m_suppressImportRecording = true;
    trial.m_logical = m_logical;
    HirModule scratchMod;
    trial.checkDeclarations(files, scratchMod);
    trial.m_hirMod = &scratchMod;

    struct FuncCallEdge {
        const AstFuncDecl* calleeDecl = nullptr;
        std::vector<HirGenericArgBinding> argBindings;
    };
    struct TypeInstEdge {
        const AstTypeDecl* calleeTypeDecl = nullptr;
        std::vector<HirGenericArgBinding> argBindings;
    };

    std::unordered_map<const AstFuncDecl*, std::vector<FuncCallEdge>> funcToFuncEdges;
    std::unordered_map<const AstFuncDecl*, std::vector<TypeInstEdge>> funcToTypeEdges;
    std::unordered_map<const AstTypeDecl*, std::vector<FuncCallEdge>> typeToFuncEdges;
    std::unordered_map<const AstTypeDecl*, std::vector<TypeInstEdge>> typeToTypeEdges;

    uint32_t nextPlaceholderSeq = 0;
    auto makePlaceholders = [&](const std::vector<AstTypeParam>& tps, const std::vector<AstWhereConstraint>& wheres, const std::string& file, bool isOwner) {
        std::vector<TypeId> ids;
        ids.reserve(tps.size());
        GenericTypeArgScope tempScope;
        for (size_t i = 0; i < tps.size(); ++i) {
            TypeId pid = trial.m_types.reserveClass(tps[i].name, "$demand_tp_" + std::to_string(nextPlaceholderSeq++), false, false, false, false, false);
            trial.m_parameters.emplace(pid, tps[i].name);
            if (isOwner) {
                trial.m_demandOwnerParamIndex[pid] = static_cast<uint32_t>(i);
            } else {
                trial.m_demandFuncParamIndex[pid] = static_cast<uint32_t>(i);
            }
            tempScope.bindings[tps[i].name] = pid;
            ids.push_back(pid);
        }
        trial.m_typeParamStack.push_back(std::move(tempScope));
        for (size_t i = 0; i < tps.size(); ++i) {
            std::vector<TypeId> ifaceBounds;
            auto tryAddBound = [&](const AstTypeName& bAst) {
                if ((bAst.name == "AnyRef" || bAst.name == "AnyValue") && bAst.typeArgs.empty() && !bAst.isFuncType) {
                    return;
                }
                size_t savedErr = trial.m_diag.items().size();
                TypeId btid = trial.resolveTypeName(bAst, file);
                trial.m_diag.truncate(savedErr);
                if (trial.m_types.isValid(btid) && trial.m_types.get(btid).kind == TypeKind::Interface) {
                    if (std::find(ifaceBounds.begin(), ifaceBounds.end(), btid) == ifaceBounds.end()) {
                        ifaceBounds.push_back(btid);
                    }
                }
            };
            if (tps[i].hasUpperBound) {
                tryAddBound(tps[i].upperBound);
            }
            for (const auto& wc : wheres) {
                if (wc.paramName == tps[i].name) {
                    tryAddBound(wc.bound);
                }
            }
            if (!ifaceBounds.empty()) {
                trial.m_types.setTypeInterfaces(ids[i], std::move(ifaceBounds));
            }
        }
        trial.m_typeParamStack.pop_back();
        return ids;
    };

    auto recordMasksToOwner = [&](uint64_t ownerMask, const AstTypeDecl* ownerDecl) {
        if (ownerDecl == nullptr || ownerMask == 0ULL) {
            return;
        }
        ensureTypeVectors(ownerDecl);
        auto& vec = typeNeedsRt[ownerDecl];
        for (size_t i = 0; i < vec.size() && i < 64u; ++i) {
            if ((ownerMask & (1ULL << i)) != 0ULL) {
                vec[i] = true;
            }
        }
    };
    auto recordMasksToFuncForce = [&](uint64_t funcMask, const AstFuncDecl* funcDecl) {
        if (funcDecl == nullptr || funcMask == 0ULL) {
            return;
        }
        ensureFuncVectors(funcDecl);
        auto& vec = funcForceSpec[funcDecl];
        for (size_t i = 0; i < vec.size() && i < 64u; ++i) {
            if ((funcMask & (1ULL << i)) != 0ULL) {
                vec[i] = true;
            }
        }
    };

    std::unordered_set<const AstTypeDecl*> arrayBackedOwners;
    const auto needsOwnerSlot = [&](const AstTypeDecl* decl) { return decl && decl->kind != AstTypeDeclKind::Class && !arrayBackedOwners.contains(decl); };
    std::unordered_set<const HirExpr*> inlinedClosureCreates;
    auto scanBoundHirTree = [&](auto& self, const HirExpr& root, const AstFuncDecl* curFuncDecl, const AstTypeDecl* curOwnerDecl, bool insideLocalClass) -> void {
        auto recordContext = [&](TypeId target) {
            const auto binding = trial.classifySymbolicType(target);
            // 引用所有者由接收者提供具体实参。值所有者和局部类没有可用的对象上下文
            if (insideLocalClass || needsOwnerSlot(curOwnerDecl))
                recordMasksToOwner(binding.mentionedOwnerParamMask, curOwnerDecl);
            if (insideLocalClass) {
                recordMasksToFuncForce(binding.mentionedCallerParamMask, curFuncDecl);
            } else if (curFuncDecl && binding.mentionedCallerParamMask) {
                ensureFuncVectors(curFuncDecl);
                auto& needs = funcNeedsWitness[curFuncDecl];
                for (size_t i = 0; i < needs.size() && i < 64u; ++i)
                    if (binding.mentionedCallerParamMask & (1ULL << i))
                        needs[i] = true;
            }
        };
        walkHir(root, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, HirExpr>) {
                if ((node.kind == HirExpr::Kind::Call || node.kind == HirExpr::Kind::MethodCall) && node.symbolId < scratchMod.functions.size() && scratchMod.functions[node.symbolId].isInline) {
                    const auto& calleeFn = scratchMod.functions[node.symbolId];
                    for (const auto& ca : node.callArgs) {
                        if (ca.paramIndex >= calleeFn.params.size() || !ca.value) {
                            continue;
                        }
                        bool isNo = (ca.paramIndex < calleeFn.paramIsNoinline.size()) && calleeFn.paramIsNoinline[ca.paramIndex];
                        TypeId pt = calleeFn.params[ca.paramIndex].type;
                        bool isFuncParam = trial.m_types.isValid(pt) && trial.m_types.get(trial.m_types.unwrapNullable(pt)).kind == TypeKind::Function;
                        if (!isNo && isFuncParam && ca.value->kind == HirExpr::Kind::ClosureCreate && ca.value->closureFunc) {
                            inlinedClosureCreates.insert(ca.value.get());
                        }
                    }
                }
                if (node.kind == HirExpr::Kind::ClosureCreate && !inlinedClosureCreates.contains(&node)) {
                    if (trial.m_types.isValid(node.type)) {
                        HirGenericArgBinding b = trial.classifySymbolicType(node.type);
                        recordMasksToOwner(b.mentionedOwnerParamMask, curOwnerDecl);
                        recordMasksToFuncForce(b.mentionedCallerParamMask, curFuncDecl);
                    }
                }
                if (node.kind == HirExpr::Kind::TypeCheck || node.kind == HirExpr::Kind::TypeCast) {
                    if (node.checkEnumVariantOrdinal < 0 && trial.m_types.isValid(node.castTargetType))
                        recordContext(node.castTargetType);
                } else if (node.kind == HirExpr::Kind::RawArrayAlloc || (node.kind == HirExpr::Kind::DataCopyCall && hasClassContext(trial.m_types, node.type))) {
                    recordContext(node.type);
                } else if (node.kind == HirExpr::Kind::CallbackAlloc) {
                    if (trial.m_types.isValid(node.castTargetType)) {
                        HirGenericArgBinding b = trial.classifySymbolicType(node.castTargetType);
                        recordMasksToOwner(b.mentionedOwnerParamMask, curOwnerDecl);
                        recordMasksToFuncForce(b.mentionedCallerParamMask, curFuncDecl);
                    }
                } else if (node.kind == HirExpr::Kind::When) {
                    for (const auto& we : node.whenEntries) {
                        for (const auto& wc : we.conditions) {
                            if ((wc.kind == HirWhenCondition::Kind::IsType || wc.kind == HirWhenCondition::Kind::NotIsType) && wc.enumVariantOrdinal < 0 && trial.m_types.isValid(wc.targetType)) {
                                recordContext(wc.targetType);
                            }
                        }
                    }
                }
                if ((node.kind == HirExpr::Kind::Call || node.kind == HirExpr::Kind::MethodCall) && node.genericCall && node.symbolId < trial.m_funcSigs.size()) {
                    if (trial.m_funcSigs[node.symbolId].isCtor && hasClassContext(trial.m_types, node.type))
                        recordContext(node.type);
                    if (node.genericCall->arrayType != INVALID_TYPE_ID)
                        recordContext(node.genericCall->arrayType);
                    const AstFuncDecl* calleeDecl = trial.m_funcSigs[node.symbolId].astDecl;
                    if (calleeDecl != nullptr && !calleeDecl->typeParams.empty()) {
                        ensureFuncVectors(calleeDecl);
                        std::vector<HirGenericArgBinding> bindings;
                        bindings.reserve(node.genericCall->arguments.size());
                        for (TypeId argT : node.genericCall->arguments) {
                            HirGenericArgBinding ab = trial.classifySymbolicType(argT);
                            if (insideLocalClass && ab.mentionedCallerParamMask != 0ULL) {
                                ab.requiresSpecialization = true;
                            }
                            bindings.push_back(ab);
                        }
                        if (curFuncDecl != nullptr) {
                            funcToFuncEdges[curFuncDecl].push_back(FuncCallEdge{calleeDecl, bindings});
                        }
                        if (curOwnerDecl != nullptr) {
                            typeToFuncEdges[curOwnerDecl].push_back(FuncCallEdge{calleeDecl, std::move(bindings)});
                        }
                    }
                }
                auto checkInstantiatedType = [&](TypeId tid) {
                    if (!trial.m_types.isValid(tid)) {
                        return;
                    }
                    TypeId base = trial.m_types.unwrapNullable(tid);
                    const TypeInfo& ti = trial.m_types.get(base);
                    if ((ti.isLocal || ti.isAnonymous) && !insideLocalClass) {
                        for (const auto& lfn : scratchMod.functions) {
                            if (lfn.ownerStructType == base && lfn.body) {
                                self(self, *lfn.body, curFuncDecl, curOwnerDecl, true);
                            }
                        }
                    }
                    if (!ti.genericDisplayArgs.empty()) {
                        TypeId canon = trial.m_types.canonicalOf(base);
                        const AstTypeDecl* tdecl = nullptr;
                        if (auto sit = trial.m_structs.find(canon); sit != trial.m_structs.end()) {
                            tdecl = sit->second.astDecl;
                        } else if (auto iit = trial.m_interfaces.find(canon); iit != trial.m_interfaces.end()) {
                            tdecl = iit->second.astDecl;
                        }
                        if (tdecl != nullptr && !tdecl->typeParams.empty()) {
                            ensureTypeVectors(tdecl);
                            std::vector<HirGenericArgBinding> tbindings;
                            tbindings.reserve(ti.genericDisplayArgs.size());
                            for (TypeId ga : ti.genericDisplayArgs) {
                                tbindings.push_back(trial.classifySymbolicType(ga));
                            }
                            if (curFuncDecl != nullptr) {
                                funcToTypeEdges[curFuncDecl].push_back(TypeInstEdge{tdecl, tbindings});
                            }
                            if (curOwnerDecl != nullptr) {
                                typeToTypeEdges[curOwnerDecl].push_back(TypeInstEdge{tdecl, std::move(tbindings)});
                            }
                        }
                    }
                };
                checkInstantiatedType(node.type);
                checkInstantiatedType(node.castTargetType);
            } else if constexpr (std::is_same_v<N, HirStmt>) {
                if (trial.m_types.isValid(node.varType)) {
                    TypeId base = trial.m_types.unwrapNullable(node.varType);
                    const TypeInfo& ti = trial.m_types.get(base);
                    if (!ti.genericDisplayArgs.empty()) {
                        TypeId canon = trial.m_types.canonicalOf(base);
                        if (auto sit = trial.m_structs.find(canon); sit != trial.m_structs.end() && sit->second.astDecl && !sit->second.astDecl->typeParams.empty()) {
                            ensureTypeVectors(sit->second.astDecl);
                            std::vector<HirGenericArgBinding> tbindings;
                            for (TypeId ga : ti.genericDisplayArgs) {
                                tbindings.push_back(trial.classifySymbolicType(ga));
                            }
                            if (curFuncDecl != nullptr) {
                                funcToTypeEdges[curFuncDecl].push_back(TypeInstEdge{sit->second.astDecl, tbindings});
                            }
                            if (curOwnerDecl != nullptr) {
                                typeToTypeEdges[curOwnerDecl].push_back(TypeInstEdge{sit->second.astDecl, std::move(tbindings)});
                            }
                        }
                    }
                }
            }
            return true;
        });
    };

    auto inspectFuncTemplate = [&](const GenericFuncTemplate& t, const AstTypeDecl* ownerDecl) {
        if (t.astDecl == nullptr || !t.astDecl->body) {
            return;
        }
        const AstFuncDecl& d = *t.astDecl;
        if (ensureFuncVectors(&d))
            return;
        trial.m_demandFuncParamIndex.clear();
        trial.m_currentFile = t.sourceFile;
        trial.m_diag.truncate(0);
        auto args = makePlaceholders(d.typeParams, d.whereConstraints, t.sourceFile, false);
        bool shared = false;
        TypeId result = INVALID_TYPE_ID;
        std::vector<TypeId> params;
        trial.m_demandInspecting = &d;
        uint32_t symFid = trial.instantiateGenericFunc(t, 0, args, d.loc, shared, result, params);
        trial.drainPendingGenericInstantiations(scratchMod);
        if (symFid < scratchMod.functions.size() && scratchMod.functions[symFid].body) {
            scanBoundHirTree(scanBoundHirTree, *scratchMod.functions[symFid].body, &d, ownerDecl, false);
        }
        // 同步扫描该泛型函数声明的默认参数表达式
        if (symFid < trial.m_funcSigs.size()) {
            auto sig = trial.m_funcSigs[symFid];
            auto scope = sig.typeParamBindings;
            if (auto oit = trial.m_structs.find(sig.ownerStructType); oit != trial.m_structs.end()) {
                scope.insert(oit->second.typeParamBindings.begin(), oit->second.typeParamBindings.end());
            }
            trial.m_typeParamStack.push_back({std::move(scope)});
            for (size_t pi = 0; pi < sig.paramDefaults.size(); ++pi) {
                if (const AstExpr* defAst = sig.paramDefaults[pi]) {
                    trial.m_diag.truncate(0);
                    trial.m_collectDemandBindings = true;
                    auto defHir = trial.checkDefaultExprImpl(*defAst, sig.paramTypes.at(pi), sig.paramTypes, sig.paramNames, pi, sig.paramSymTypes);
                    trial.m_collectDemandBindings = false;
                    trial.drainPendingGenericInstantiations(scratchMod);
                    if (defHir) {
                        scanBoundHirTree(scanBoundHirTree, *defHir, &d, ownerDecl, false);
                    }
                }
            }
            trial.m_typeParamStack.pop_back();
        }
        trial.m_demandInspecting = nullptr;
        trial.m_demandFuncParamIndex.clear();
    };

    auto inspectFuncGroups = [&](const std::unordered_map<std::string, std::vector<GenericFuncTemplate>>& groups, const AstTypeDecl* ownerDecl) {
        auto copy = groups;
        for (const auto& [name, list] : copy) {
            (void)name;
            for (const auto& t : list) {
                inspectFuncTemplate(t, ownerDecl);
            }
        }
    };

    trial.m_demandOwnerParamIndex.clear();
    inspectFuncGroups(trial.m_genericFuncs, nullptr);
    inspectFuncGroups(trial.m_genericExtFuncs, nullptr);
    auto baseRegisteredTypes = trial.m_typeOrder;
    for (TypeId tid : baseRegisteredTypes) {
        if (trial.m_types.get(tid).genericBaseName.empty()) {
            const auto& ownerMeta = trial.m_structs.at(tid);
            if (!ownerMeta.genericMethods.empty()) {
                inspectFuncGroups(ownerMeta.genericMethods, nullptr);
            }
        }
    }

    auto genericTypesCopy = trial.m_genericTypes;
    for (const auto& [name, list] : genericTypesCopy) {
        (void)name;
        for (const auto& gt : list) {
            if (gt.astDecl == nullptr) {
                continue;
            }
            const AstTypeDecl& d = *gt.astDecl;
            if (ensureTypeVectors(&d))
                continue;
            trial.m_demandOwnerParamIndex.clear();
            trial.m_demandFuncParamIndex.clear();
            trial.m_currentFile = gt.sourceFile;
            trial.m_diag.truncate(0);
            auto ownerArgs = makePlaceholders(d.typeParams, d.whereConstraints, gt.sourceFile, true);
            size_t fnBefore = scratchMod.functions.size();
            trial.m_demandInspecting = nullptr;
            TypeId symOwnerId = trial.instantiateGenericType(gt.name, ownerArgs, d.loc, gt.sourceFile);
            trial.m_demandInspectingOwner = trial.m_types.canonicalOf(symOwnerId);
            trial.drainPendingGenericInstantiations(scratchMod);
            trial.m_demandInspectingOwner = INVALID_TYPE_ID;
            TypeId canonOwner = trial.m_types.canonicalOf(symOwnerId);
            if (auto meta = trial.m_structs.find(canonOwner); meta != trial.m_structs.end() && arrayBackedOwner(trial.m_types, trial.m_symTypes, canonOwner, trial.symDeclOf(&d), &d, meta->second.fieldSymTypes))
                arrayBackedOwners.insert(&d);
            for (size_t fi = fnBefore; fi < scratchMod.functions.size(); ++fi) {
                const auto& mfn = scratchMod.functions[fi];
                if ((mfn.ownerStructType == symOwnerId || mfn.ownerStructType == canonOwner) && mfn.body) {
                    const AstFuncDecl* mdecl = (fi < trial.m_funcSigs.size()) ? trial.m_funcSigs[fi].astDecl : nullptr;
                    if (mdecl == nullptr || mdecl->typeParams.empty()) {
                        scanBoundHirTree(scanBoundHirTree, *mfn.body, nullptr, &d, false);
                    }
                }
            }
            if (auto sit = trial.m_structs.find(symOwnerId); sit != trial.m_structs.end() && !sit->second.genericMethods.empty()) {
                inspectFuncGroups(sit->second.genericMethods, &d);
            }
            trial.m_demandOwnerParamIndex.clear();
        }
    }

    // 3. 在绑定后调用图与类型实例化图上求最小不动点（B8-1 第 2 点 + 第 5 点）
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& [callerDecl, edges] : funcToTypeEdges) {
            auto& callerForce = funcForceSpec[callerDecl];
            for (const auto& edge : edges) {
                const auto& calleeRt = typeNeedsRt[edge.calleeTypeDecl];
                for (size_t r = 0; r < edge.argBindings.size() && r < calleeRt.size(); ++r) {
                    if (!calleeRt[r]) {
                        continue;
                    }
                    uint64_t mask = edge.argBindings[r].mentionedCallerParamMask;
                    for (size_t k = 0; k < callerForce.size() && k < 64u; ++k) {
                        if ((mask & (1ULL << k)) != 0ULL && !callerForce[k]) {
                            callerForce[k] = true;
                            changed = true;
                        }
                    }
                }
            }
        }
        for (const auto& [ownerDecl, edges] : typeToTypeEdges) {
            auto& ownerRt = typeNeedsRt[ownerDecl];
            for (const auto& edge : edges) {
                const auto& calleeRt = typeNeedsRt[edge.calleeTypeDecl];
                for (size_t r = 0; r < edge.argBindings.size() && r < calleeRt.size(); ++r) {
                    if (!calleeRt[r]) {
                        continue;
                    }
                    uint64_t mask = edge.argBindings[r].mentionedOwnerParamMask;
                    for (size_t i = 0; i < ownerRt.size() && i < 64u; ++i) {
                        if ((mask & (1ULL << i)) != 0ULL && !ownerRt[i]) {
                            ownerRt[i] = true;
                            changed = true;
                        }
                    }
                }
            }
        }
        for (const auto& [ownerDecl, edges] : typeToFuncEdges) {
            auto& ownerRt = typeNeedsRt[ownerDecl];
            for (const auto& edge : edges) {
                const auto& calleeForce = funcForceSpec[edge.calleeDecl];
                const auto& calleeWit = funcNeedsWitness[edge.calleeDecl];
                for (size_t r = 0; r < edge.argBindings.size(); ++r) {
                    bool needsAny = (r < calleeForce.size() && calleeForce[r]) || ((needsOwnerSlot(ownerDecl) || edge.argBindings[r].requiresSpecialization) && r < calleeWit.size() && calleeWit[r]);
                    if (!needsAny) {
                        continue;
                    }
                    uint64_t mask = edge.argBindings[r].mentionedOwnerParamMask;
                    for (size_t i = 0; i < ownerRt.size() && i < 64u; ++i) {
                        if ((mask & (1ULL << i)) != 0ULL && !ownerRt[i]) {
                            ownerRt[i] = true;
                            changed = true;
                        }
                    }
                }
            }
        }
        for (const auto& [callerDecl, edges] : funcToFuncEdges) {
            auto& callerForce = funcForceSpec[callerDecl];
            auto& callerWit = funcNeedsWitness[callerDecl];
            for (const auto& edge : edges) {
                const auto& calleeForce = funcForceSpec[edge.calleeDecl];
                const auto& calleeWit = funcNeedsWitness[edge.calleeDecl];
                for (size_t r = 0; r < edge.argBindings.size(); ++r) {
                    const auto& ab = edge.argBindings[r];
                    if (r < calleeForce.size() && calleeForce[r]) {
                        for (size_t k = 0; k < callerForce.size() && k < 64u; ++k) {
                            if ((ab.mentionedCallerParamMask & (1ULL << k)) != 0ULL && !callerForce[k]) {
                                callerForce[k] = true;
                                changed = true;
                            }
                        }
                    }
                    if (r < calleeWit.size() && calleeWit[r]) {
                        for (size_t k = 0; k < callerForce.size() && k < 64u; ++k) {
                            if (!(ab.mentionedCallerParamMask & (1ULL << k)))
                                continue;
                            if (ab.requiresSpecialization && !callerForce[k]) {
                                callerForce[k] = true;
                                changed = true;
                            } else if (!callerForce[k] && !callerWit[k]) {
                                callerWit[k] = true;
                                changed = true;
                            }
                        }
                    }
                }
            }
        }
        for (auto& [fdecl, fforce] : funcForceSpec) {
            auto& fwit = funcNeedsWitness[fdecl];
            for (size_t k = 0; k < fforce.size() && k < fwit.size(); ++k) {
                if (fforce[k] && fwit[k]) {
                    fwit[k] = false;
                    changed = true;
                }
            }
        }
    }

    m_symExprCheckBindings = std::move(trial.m_symExprCheckBindings);
    m_symWhenCondBindings = std::move(trial.m_symWhenCondBindings);
    m_symCallArgBindings = std::move(trial.m_symCallArgBindings);
    trial.m_hirMod = nullptr;

    applyCachedFlags();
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
        if (m_parameters.contains(actualArg)) {
            // 占位符不参加约束满足性检查，但约束本身仍需在声明文件绑定。
            if (boundAst.name != "AnyValue")
                resolveTypeName(boundAst, file);
            return;
        }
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
    TypeId target = INVALID_TYPE_ID;
    {
        bool savedCollect = m_collectTemplate;
        m_collectTemplate = false;
        target = resolveTypeName(decl.targetType, info.sourceFile);
        m_collectTemplate = savedCollect;
    }
    m_typeParamStack.pop_back();
    info.resolving = false;
    return target;
}

// 只沿实参计数，名义声明的递归字段不构成增长
bool TypeChecker::checkGenericExpansion(const std::vector<TypeId>& args, size_t rootBytes, const SourceLoc& loc, const std::string& file) {
    size_t nodes = rootBytes ? 1u : 0u;
    size_t bytes = rootBytes ? rootBytes + 1u + args.size() : 0u;
    bool fits = true;
    auto count = [&](auto& self, TypeId id, size_t depth) -> void {
        if (!fits || !m_types.isValid(id))
            return;
        if (++nodes > YK_TYPE_MAX_NODES || depth > YK_TYPE_MAX_DEPTH) {
            fits = false;
            return;
        }
        bytes += m_types
                     .contextSigOf(id,
                                   [&](TypeId child) {
                                       const bool suffix = m_types.isNullable(id) && m_types.get(child).kind != TypeKind::Function;
                                       self(self, child, depth + (suffix ? 0u : 1u));
                                       return std::string{};
                                   })
                     .size();
        fits &= bytes <= YK_TYPE_MAX_BYTES;
    };
    for (auto id : args) {
        // 函数的每个实参单独携带上下文，类型的全部实参则同属一个根
        if (!rootBytes)
            nodes = bytes = 0;
        count(count, id, rootBytes ? 1u : 0u);
        if (!fits) {
            diagError(file, loc, "generic instantiation exceeds concrete type limits (depth " + std::to_string(YK_TYPE_MAX_DEPTH) + ", nodes " + std::to_string(YK_TYPE_MAX_NODES) + ", bytes " + std::to_string(YK_TYPE_MAX_BYTES) + ")");
            m_genericExpansionError = m_diag.items().size();
            return false;
        }
    }
    return true;
}

TypeId TypeChecker::instantiateGenericType(const std::string& baseName, const std::vector<TypeId>& rawArgs, const SourceLoc& loc, const std::string& file) {
    const GenericTypeTemplate* tmplPtr = lookupGenericTypeTemplate(baseName, file);
    if (tmplPtr == nullptr || tmplPtr->astDecl == nullptr) {
        return INVALID_TYPE_ID;
    }
    const GenericTypeTemplate& tmpl = *tmplPtr;
    const AstTypeDecl& decl = *tmpl.astDecl;
    struct CollectGuard {
        bool& flag;
        bool saved;
        CollectGuard(bool& f, bool next) : flag(f), saved(f) {
            flag = next;
        }
        ~CollectGuard() {
            flag = saved;
        }
    } collectGuard(m_collectTemplate, m_collectTemplate && (m_inspectingType == &decl));
    const std::string& realName = tmpl.name;
    checkPrivateDepLeak(tmpl.ownerModule, realName, loc, file);
    if (tmpl.isDep && tmpl.ownerModule != m_moduleName) {
        std::string ns = tmpl.ownerNamespace.empty() ? tmpl.ownerModule : tmpl.ownerNamespace;
        deferBody(tmpl.ownerModule, "gtype:" + ns + "::" + realName, decl);
    }
    if (!checkTypeParamConstraints(decl.typeParams, decl.whereConstraints, rawArgs, loc, tmpl.sourceFile)) {
        return INVALID_TYPE_ID;
    }
    if (isStdFfiNativeCallbackType(tmpl) && !rawArgs.empty()) {
        bool isSymbolicTrial = m_preMaterializingSharedType || (m_proof && m_parameters.contains(rawArgs[0])) || (m_analyzingDemands && classifySymbolicType(rawArgs[0]).mentionedCallerParamMask != 0ULL) ||
                               (m_analyzingDemands && classifySymbolicType(rawArgs[0]).mentionedOwnerParamMask != 0ULL);
        if (!isSymbolicTrial && !checkNativeCallbackFuncType(rawArgs[0], "std.ffi.NativeCallback", loc, file)) {
            return INVALID_TYPE_ID;
        }
    }

    // 实参已在调用点解析。声明不能捕获触发实例化的函数或外层类的参数。
    DeclarationScope declarationScope(*this, false, true, false);

    std::string manglePrefix = tmpl.ownerNamespace.empty() ? realName : (tmpl.ownerNamespace + "." + realName);
    if (decl.visibility == AstVisibility::Private) {
        manglePrefix += "$f" + std::to_string(tmpl.ownerFileId);
    }
    const size_t rootBytes = tmpl.ownerModule == "std" && realName == "Array" ? realName.size() : manglePrefix.size() + (tmpl.ownerModule.empty() ? 0u : tmpl.ownerModule.size() + 2u);
    if (!checkGenericExpansion(rawArgs, rootBytes, loc, file))
        return INVALID_TYPE_ID;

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
    if (decl.kind != AstTypeDeclKind::Interface && std::ranges::any_of(rawArgs, [&](auto t) { return m_types.isReference(t) && t != m_types.anyRefType(); }))
        ensureSharingPlan();
    auto proofKey = m_proof ? std::string{} : instanceKey(&decl, rawArgs);
    bool split = (decl.kind != AstTypeDeclKind::Interface && (m_proof || !m_plan.proven.contains(proofKey)));
    bool anyShared = false;
    bool hasValueOrSpecializedArg = false;
    for (size_t i = 0; i < rawArgs.size(); ++i) {
        bool needsRt = (i < tmpl.paramNeedsRuntimeType.size()) && tmpl.paramNeedsRuntimeType[i];
        if (split && m_types.isReference(rawArgs[i]) && rawArgs[i] != m_types.anyRefType())
            needsRt = true;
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
    const bool canonIsExternalShared = !m_proof && tmpl.isDep && !tmpl.ownerModule.empty() && tmpl.ownerModule != m_moduleName && !hasValueOrSpecializedArg && canPreMaterializeSharedGeneric(tmpl);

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

        m_types.setDeclarationModule(canonTid, tmpl.ownerModule);
        m_types.setGenericMetadata(canonTid, realName, canonRuntime, canonArgs, argIsShared, manglePrefix, argIsShared);
        if (split && hasValueOrSpecializedArg) {
            auto runtimeArgs = canonArgs;
            std::vector<bool> identityErased(runtimeArgs.size(), false);
            std::string runtimeName = realName + "<";
            for (size_t j = 0; j < runtimeArgs.size(); ++j) {
                bool erased = m_types.isReference(rawArgs[j]) && !(j < tmpl.paramNeedsRuntimeType.size() && tmpl.paramNeedsRuntimeType[j]);
                identityErased[j] = erased;
                if (erased)
                    runtimeArgs[j] = m_types.anyRefType();
                if (j)
                    runtimeName += ", ";
                runtimeName += erased ? "*" : m_types.nameOf(rawArgs[j]);
            }
            m_types.setGenericMetadata(canonTid, realName, runtimeName + ">", canonArgs, argIsShared, manglePrefix, std::move(identityErased));
            m_types.setDispatchIdentity(canonTid,
                                        TypeTable::computeTypeHash((decl.kind == AstTypeDeclKind::Class  ? "class:"
                                                                    : decl.kind == AstTypeDeclKind::Enum ? "enum:"
                                                                                                         : "struct:") +
                                                                   formatMangleName(runtimeArgs)),
                                        m_plan.equality.contains(proofKey) ? m_plan.equality.at(proofKey) : 0);
        }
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
        SymTypeParamScope canonSymScope = makeTypeSymParamScope(decl, tmpl.sourceFile, true, canonTid);
        m_symTypeParamStack.push_back(canonSymScope);
        m_symTypeActive = !canonSymScope.bindings.empty();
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
                validateTypeInterfaceOverrides(m_structs[canonTid], *m_hirMod);
                if (!canonIsExternalShared)
                    m_pendingGenericTypeBodies.push_back(PendingGenericTypeBody{canonTid, scope.bindings});
            }
        }
        m_symTypeParamStack.pop_back();
        m_typeParamStack.pop_back();
    }

    if (m_proof && !m_templatesOnly && split && std::ranges::any_of(rawArgs, [&](auto t) { return m_types.isReference(t) && t != m_types.anyRefType(); }))
        m_typeRequests.push_back({tmpl, rawArgs, canonTid});
    if (!anyShared) {
        m_genericTypeInstCache[displayKey] = canonTid;
        m_usedGenericInstTypes.insert(canonTid);
        return canonTid;
    }
    // 构建规范实例会递归解析其他类型的父接口，期间可能已登记同一逻辑视图
    if (auto existing = m_genericTypeInstCache.find(displayKey); existing != m_genericTypeInstCache.end())
        return existing->second;

    // 2. 存在被共享的引用类型实参：创建逻辑视图类型（共享 canonTid 的物理布局、YkTypeDesc、TypeId 和方法代码）
    std::string viewDisplay = formatDisplayName(rawArgs);
    TypeId viewTid = m_types.createSharedGenericView(canonTid, viewDisplay, realName, rawArgs, argIsShared);
    m_genericTypeInstCache[displayKey] = viewTid;
    m_usedGenericInstTypes.insert(viewTid);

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
                    pit->second.declaringInterface = viewTid;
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
            // 默认实参绑定到声明接口的逻辑视图，分派仍使用共享的运行时类型哈希
            ms.declaringInterface = viewTid;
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
        for (auto& sl : vim.slots) {
            const auto* owner = m_interfaces.at(sl.declaringInterface).astDecl;
            if (owner == &decl) {
                sl.declaringInterface = viewTid;
                continue;
            }
            // 父槽在子接口中可重新编号，按原声明及其声明槽投影，不能按重载名和参数个数猜测
            const auto parent = std::ranges::find_if(vim.allSupers, [&](TypeId id) { return m_interfaces.at(id).astDecl == owner; });
            if (parent == vim.allSupers.end() || sl.declarationSlot >= m_interfaces.at(*parent).slots.size()) {
                diagError(tmpl.sourceFile, decl.loc, "missing inherited interface slot for '" + sl.name + "'");
                continue;
            }
            const auto& source = m_interfaces.at(*parent).slots[sl.declarationSlot];
            sl.declaringInterface = *parent;
            sl.paramTypes = source.paramTypes;
            sl.returnType = source.returnType;
        }
        m_types.setTypeInterfaces(viewTid, std::move(implIfaces));
        m_interfaces.emplace(viewTid, std::move(vim));
    } else {
        StructMeta vmeta = m_structs[canonTid];
        vmeta.typeId = viewTid;
        vmeta.typeParamBindings = viewScope.bindings;
        for (auto& [name, methods] : vmeta.genericMethods)
            for (auto& method : methods)
                method.ownerStructType = viewTid;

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
        projectInheritedMembers(vmeta);
        // 记录成员方法的逻辑参数与返回类型
        for (const auto& kv : vmeta.methodOverloads) {
            for (uint32_t fid : kv.second) {
                // 值拷贝 FuncSig，防止后续闭包适配器构建或类型转换扩容 m_funcSigs 导致引用悬空
                FuncSig sig = m_funcSigs[fid];
                if (sig.astDecl != nullptr && !vmeta.inheritedMembers.contains(fid)) {
                    const std::string& declFile = tmpl.sourceFile;
                    std::vector<TypeId> lps;
                    lps.push_back(viewTid);
                    for (const auto& p : sig.astDecl->params) {
                        lps.push_back(resolveTypeName(p.type, declFile));
                    }
                    const TypeId logicalRet = sig.astDecl->hasReturnType ? resolveTypeName(sig.astDecl->returnType, declFile) : INVALID_TYPE_ID;
                    vmeta.logicalMethodParamTypes[fid] = std::move(lps);
                    if (sig.astDecl->hasReturnType) {
                        vmeta.logicalMethodRetTypes[fid] = logicalRet;
                    } else if (auto results = m_plan.memberResults.find(proofKey); results != m_plan.memberResults.end() && results->second.contains(sig.astDecl)) {
                        vmeta.logicalMethodRetTypes[fid] = rawArgs.at(results->second.at(sig.astDecl));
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
        for (size_t si = 0; si < vmeta.secondaryCtorFuncIds.size() && si < decl.secondaryCtors.size(); ++si) {
            uint32_t scid = vmeta.secondaryCtorFuncIds[si];
            std::vector<TypeId> lps;
            for (const auto& p : decl.secondaryCtors[si].params) {
                lps.push_back(resolveTypeName(p.type, tmpl.sourceFile));
            }
            vmeta.logicalMethodParamTypes[scid] = std::move(lps);
            vmeta.logicalMethodRetTypes[scid] = viewTid;
        }
        m_structs.emplace(viewTid, std::move(vmeta));
        if (!m_proof && m_hirMod != nullptr) {
            bool hasUnannotated = false;
            for (const auto& bf : decl.bodyFields) {
                if (!bf.hasTypeAnnot && bf.initExpr != nullptr) {
                    hasUnannotated = true;
                    break;
                }
            }
            if (hasUnannotated) {
                // 直接从规范声明保留的 SymType 替换得到视图逻辑字段类型，不再启动隔离试检 TypeChecker
                populateSymBindingsForView(m_structs[viewTid], canonTid, viewTid, decl, rawArgs, tmpl.sourceFile);
                // 若存在依赖具体擦除实参的推断字段（InstDependent），就地在视图绑定下推断该字段类型
                auto cit = m_structs.find(canonTid);
                if (cit != m_structs.end()) {
                    for (const auto& bf : decl.bodyFields) {
                        if (bf.hasTypeAnnot || bf.initExpr == nullptr) {
                            continue;
                        }
                        auto cpit = cit->second.props.find(bf.name);
                        if (cpit == cit->second.props.end() || !m_symTypes.containsInstDependent(cpit->second.symType) || m_symTypes.containsUnknown(cpit->second.symType)) {
                            continue;
                        }
                        if (m_structs[viewTid].logicalFieldTypes.contains(bf.name)) {
                            continue;
                        }
                        FuncCheckState savedSt = std::move(m_state);
                        std::string savedFile = m_currentFile;
                        bool savedSuppress = m_suppressImportRecording;
                        m_state = FuncCheckState{};
                        m_currentFile = tmpl.sourceFile;
                        m_suppressImportRecording = true;
                        m_state.currentStructType = viewTid;
                        pushScope();
                        for (const auto& pp : decl.primaryParams) {
                            LocalBinding lb;
                            lb.id = m_state.nextLocalId++;
                            lb.isParam = true;
                            lb.isVal = true;
                            lb.type = resolveTypeName(pp.type, tmpl.sourceFile);
                            declareLocal(pp.name, lb, pp.loc);
                        }
                        auto inf = checkExpr(*bf.initExpr, INVALID_TYPE_ID, false);
                        popScope();
                        m_suppressImportRecording = savedSuppress;
                        m_currentFile = savedFile;
                        m_state = std::move(savedSt);
                        if (m_types.isValid(inf->type) && inf->type != m_types.nothingType()) {
                            m_structs[viewTid].logicalFieldTypes[bf.name] = inf->type;
                        }
                    }
                }
            }
        }
    }

    m_typeParamStack.pop_back();
    return viewTid;
}

void TypeChecker::drainPendingGenericInstantiations(HirModule& mod) {
    bool savedInGen = m_inGenericInstantiation;
    m_inGenericInstantiation = true;
    auto stopped = [&]() {
        // 重载试探撤回诊断后恢复。超限才阻断剩余分支，避免指数展开
        if (m_genericExpansionError > m_diag.items().size())
            m_genericExpansionError = 0;
        if (!m_genericExpansionError)
            return false;
        m_pendingGenericTypeBodies.clear();
        m_pendingGenericFuncBodies.clear();
        return true;
    };
    while (!m_pendingGenericTypeBodies.empty() || !m_pendingGenericFuncBodies.empty()) {
        while (!m_pendingGenericTypeBodies.empty() && !stopped()) {
            PendingGenericTypeBody item = std::move(m_pendingGenericTypeBodies.back());
            m_pendingGenericTypeBodies.pop_back();
            m_typeParamStack.push_back(GenericTypeArgScope{item.typeParamBindings});
            auto sit = m_structs.find(item.typeId);
            if (sit != m_structs.end()) {
                auto& meta = sit->second;
                const SymEnvironment symEnv = enterOwnerSymEnvironment(meta.astDecl, meta.sourceFile, meta.typeId);
                std::string savedFile = m_currentFile;
                m_currentFile = meta.sourceFile;
                auto savedCollect = m_collectTemplate;
                auto savedCollectDemands = m_collectDemandBindings;
                m_collectTemplate = item.typeId == m_inspectingOwner;
                m_collectDemandBindings = m_analyzingDemands && (item.typeId == m_demandInspectingOwner);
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
                m_collectDemandBindings = savedCollectDemands;
                m_collectTemplate = savedCollect;
                m_currentFile = savedFile;
            }
            m_typeParamStack.pop_back();
        }
        while (!m_pendingGenericFuncBodies.empty() && !stopped()) {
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
        if (ci.kind != TypeKind::Function || ci.isSuspend != pattern.isSuspend) {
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
    struct CollectGuard {
        bool& flag;
        bool saved;
        CollectGuard(bool& f, bool next) : flag(f), saved(f) {
            flag = next;
        }
        ~CollectGuard() {
            flag = saved;
        }
    } collectGuard(m_collectTemplate, m_collectTemplate && (m_inspecting == &f));
    const bool isMemberMethod = m_types.isValid(tmpl.ownerStructType);
    if (isMemberMethod) {
        checkTypePrivateDepLeak(tmpl.ownerStructType, loc, m_currentFile);
    } else {
        checkPrivateDepLeak(tmpl.ownerModule, tmpl.name, loc, m_currentFile);
    }
    if (tmpl.isDep && tmpl.ownerModule != m_moduleName) {
        std::string ns = tmpl.ownerNamespace.empty() ? tmpl.ownerModule : tmpl.ownerNamespace;
        std::string contractSym = isMemberMethod ? (m_types.get(tmpl.ownerStructType).mangleName + "." + tmpl.name) : tmpl.name;
        // 占位符绑定完成后再编码重载，保留同一声明在不同所有者上的导入。
        if (!m_suppressImportRecording)
            m_importGenericFunctions[&f].insert(tmpl.ownerModule + "|gfunc:" + ns + "::" + contractSym);
    }
    if (!checkGenericExpansion(rawArgs, 0u, loc, m_currentFile) || !checkTypeParamConstraints(f.typeParams, f.whereConstraints, rawArgs, loc, tmpl.sourceFile)) {
        return INVALID_LIR_ID;
    }

    // 计算调用点精确逻辑签名（rawArgs）
    {
        GenericTypeArgScope rawScope;
        if (isMemberMethod) {
            if (auto sit = m_structs.find(tmpl.ownerStructType); sit != m_structs.end()) {
                for (const auto& [k, v] : sit->second.typeParamBindings) {
                    rawScope.bindings[k] = v;
                }
            }
        }
        for (size_t i = 0; i < f.typeParams.size(); ++i) {
            rawScope.bindings[f.typeParams[i].name] = rawArgs[i];
        }
        m_typeParamStack.push_back(std::move(rawScope));
        if (isMemberMethod) {
            outLogicalParamTypes.push_back(tmpl.ownerStructType);
        } else if (f.hasReceiver) {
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
    if (!f.isInline && std::ranges::any_of(rawArgs, [&](auto t) { return m_types.isReference(t) && t != m_types.anyRefType(); }))
        ensureSharingPlan();
    auto proofKey = m_proof ? std::string{} : instanceKey(&f, rawArgs, tmpl.ownerStructType);
    auto required = tmpl.paramNeedsRuntimeType;
    if (auto fsIt = m_declParamForceSpecialize.find(&f); fsIt != m_declParamForceSpecialize.end()) {
        required = fsIt->second;
    }
    if (isStdFfiNativeCallbackFunc(tmpl)) {
        required.assign(rawArgs.size(), true);
    }
    if (auto ret = m_plan.inferredParameter.find(proofKey); ret != m_plan.inferredParameter.end())
        outLogicalRetType = rawArgs.at(ret->second);
    required.resize(rawArgs.size());
    std::vector<TypeId> canonArgs(rawArgs.size(), INVALID_TYPE_ID);
    for (size_t i = 0; i < rawArgs.size(); ++i) {
        if ((m_proof || !m_plan.proven.contains(proofKey)) && m_types.isReference(rawArgs[i]) && rawArgs[i] != m_types.anyRefType())
            required[i] = true;
        canonArgs[i] = canonicalArgument(m_types, rawArgs[i], f.isInline, required, i);
        outUsedSharing |= canonArgs[i] != rawArgs[i];
    }

    // 已比对方法与所有者的绑定。调用点保留上面的逻辑签名，共享体必须用定义方导出的规范接收者
    const TypeId physicalOwner = isMemberMethod && !f.isInline && !m_proof && m_plan.proven.contains(proofKey) ? m_types.canonicalOf(tmpl.ownerStructType) : tmpl.ownerStructType;
    outUsedSharing |= physicalOwner != tmpl.ownerStructType;
    (void)tmplId;
    std::string cacheKey;
    if (isMemberMethod) {
        cacheKey = "@" + std::to_string(physicalOwner) + "::";
    }
    cacheKey += std::to_string(reinterpret_cast<uintptr_t>(tmpl.astDecl)) + "<";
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
                if (isMemberMethod) {
                    if (auto sit = m_structs.find(physicalOwner); sit != m_structs.end()) {
                        for (const auto& [k, v] : sit->second.typeParamBindings) {
                            cs.bindings[k] = v;
                        }
                    }
                }
                for (size_t i = 0; i < f.typeParams.size(); ++i) {
                    cs.bindings[f.typeParams[i].name] = canonArgs[i];
                }
                bool savedInGen = m_inGenericInstantiation;
                m_inGenericInstantiation = true;
                m_typeParamStack.push_back(cs);
                for (size_t i = 0; i < f.typeParams.size(); ++i) {
                    bool needsRt = f.isInline || required[i];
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
    if (isMemberMethod) {
        if (auto sit = m_structs.find(physicalOwner); sit != m_structs.end()) {
            for (const auto& [k, v] : sit->second.typeParamBindings) {
                canonScope.bindings[k] = v;
            }
        }
    }
    for (size_t i = 0; i < f.typeParams.size(); ++i) {
        canonScope.bindings[f.typeParams[i].name] = canonArgs[i];
    }
    m_typeParamStack.push_back(canonScope);
    for (size_t i = 0; i < f.typeParams.size(); ++i) {
        bool needsRt = f.isInline || required[i];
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
    sig.name = isMemberMethod ? (m_types.get(physicalOwner).mangleName + "." + instName) : instName;
    sig.sourceFile = tmpl.sourceFile;
    sig.visibility = f.visibility;
    sig.isOperator = f.isOperator;
    sig.isInfix = f.isInfix;
    sig.isInline = f.isInline;
    sig.isSuspend = f.isSuspend;
    sig.isPublishedApi = tmpl.isPublishedApi;
    sig.loc = f.loc;
    sig.astDecl = &f;
    sig.ownerModule = tmpl.ownerModule;
    sig.ownerNamespace = tmpl.ownerNamespace;
    sig.ownerFileId = tmpl.ownerFileId;

    HirFunction hf;
    hf.runtimeTypeRequired = required;
    hf.canonicalArguments = canonArgs;
    hf.loc = f.loc;
    hf.sourceFile = tmpl.sourceFile;
    hf.ownerNamespace = tmpl.ownerNamespace;
    hf.name = sig.name;
    hf.isInline = f.isInline;
    hf.isSuspend = f.isSuspend;
    hf.isPublishedApi = sig.isPublishedApi;
    hf.isExprBody = f.isExprBody;

    if (isMemberMethod) {
        bool ownerIsClass = (m_types.get(physicalOwner).kind == TypeKind::Class);
        sig.isStructMethod = !ownerIsClass;
        sig.isClassMethod = ownerIsClass;
        sig.isMutating = f.isMutating;
        sig.ownerStructType = physicalOwner;
        hf.isStructMethod = !ownerIsClass;
        hf.isClassMethod = ownerIsClass;
        hf.isMutating = f.isMutating;
        hf.ownerStructType = physicalOwner;
        sig.paramNames.push_back("this");
        sig.paramTypes.push_back(physicalOwner);
        sig.paramDefaults.push_back(nullptr);
        sig.paramIsNoinline.push_back(false);
        sig.paramIsCrossinline.push_back(false);
        hf.paramIsNoinline.push_back(false);
        hf.paramIsCrossinline.push_back(false);
        hf.params.push_back(HirParam{0u, f.loc, "this", physicalOwner});
    } else if (f.hasReceiver) {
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
    uint32_t paramBase = (isMemberMethod || f.hasReceiver) ? 1u : 0u;
    // 在正式实例签名阶段直接记录声明级 SymType（含所有者形参 O:i 与函数形参 F:i），不再按是否擦除跳过
    {
        const SymEnvironment symEnv(*this, {}, false);
        if (isMemberMethod) {
            TypeId oc = m_types.canonicalOf(physicalOwner);
            if (auto oit = m_structs.find(oc); oit != m_structs.end() && oit->second.astDecl != nullptr && !oit->second.astDecl->typeParams.empty()) {
                m_symTypeParamStack.push_back(makeTypeSymParamScope(*oit->second.astDecl, oit->second.sourceFile, true));
                m_symTypeActive = true;
                sig.ownerSymType = makeOwnerSelfSymType(oc, *oit->second.astDecl);
            } else if (auto iit = m_interfaces.find(oc); iit != m_interfaces.end() && iit->second.astDecl != nullptr && !iit->second.astDecl->typeParams.empty()) {
                m_symTypeParamStack.push_back(makeTypeSymParamScope(*iit->second.astDecl, iit->second.sourceFile, true));
                m_symTypeActive = true;
                sig.ownerSymType = makeOwnerSelfSymType(oc, *iit->second.astDecl);
            } else {
                sig.ownerSymType = concreteSym(oc);
            }
        }
        if (!f.typeParams.empty()) {
            SymTypeParamScope fSymScope = makeFuncSymParamScope(f, tmpl.sourceFile);
            m_symTypeParamStack.push_back(std::move(fSymScope));
            m_symTypeActive = true;
        }
        if (isMemberMethod) {
            sig.paramSymTypes.push_back(sig.ownerSymType);
        } else if (f.hasReceiver) {
            sig.paramSymTypes.push_back(resolveSymTypeName(f.receiverType, tmpl.sourceFile));
        }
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
            SymTypeId ptSym = m_symTypeActive ? resolveSymTypeName(f.params[pi].type, tmpl.sourceFile) : concreteSym(pt);
            if (f.params[pi].isVararg) {
                sig.varargParamIndex = static_cast<int32_t>(paramBase + static_cast<uint32_t>(pi));
                sig.varargElemType = pt;
                TypeId listTid = instantiateGenericType("List", {pt}, f.params[pi].loc, tmpl.sourceFile);
                if (m_types.isValid(listTid)) {
                    pt = listTid;
                    if (m_symTypes.isValid(ptSym)) {
                        ptSym = m_symTypes.internGeneric("std.List", {ptSym});
                    }
                }
            }
            if (f.params[pi].type.typeArgs.empty() && !f.params[pi].type.isFuncType && tpIfaceBounds.count(f.params[pi].type.name)) {
                sig.paramInterfaceBounds[paramBase + static_cast<uint32_t>(pi)] = tpIfaceBounds[f.params[pi].type.name];
            }
            sig.paramNames.push_back(f.params[pi].name);
            sig.paramTypes.push_back(pt);
            sig.paramSymTypes.push_back(ptSym);
            sig.paramDefaults.push_back(f.params[pi].defaultValue.get());
            sig.paramIsNoinline.push_back(f.params[pi].isNoinline);
            sig.paramIsCrossinline.push_back(f.params[pi].isCrossinline);
            hf.paramIsNoinline.push_back(f.params[pi].isNoinline);
            hf.paramIsCrossinline.push_back(f.params[pi].isCrossinline);
            hf.params.push_back(HirParam{paramBase + static_cast<uint32_t>(pi), f.params[pi].loc, f.params[pi].name, pt});
        }
        if (f.hasReturnType) {
            sig.returnType = resolveTypeName(f.returnType, tmpl.sourceFile);
            sig.returnSymType = m_symTypeActive ? resolveSymTypeName(f.returnType, tmpl.sourceFile) : concreteSym(sig.returnType);
            sig.returnTypeKnown = true;
        } else if (!f.isExprBody) {
            sig.returnType = m_types.unitType();
            sig.returnSymType = concreteSym(sig.returnType);
            sig.returnTypeKnown = true;
        }
        hf.returnType = sig.returnType;
        if (m_symTypeActive) {
            fillFuncLogicalKeysFromSym(hf, sig.paramSymTypes, sig.returnSymType, false);
        }
    }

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
    if (m_proof && !m_templatesOnly && (isMemberMethod || std::ranges::any_of(rawArgs, [&](auto t) { return m_types.isReference(t) && t != m_types.anyRefType(); })))
        m_functionRequests.push_back({tmpl, rawArgs, fid});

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
        SymTypeId innerSym = expr->symType;
        auto cast = std::make_unique<HirExpr>();
        cast->kind = HirExpr::Kind::UncheckedRefCast;
        cast->loc = expr->loc;
        cast->type = targetType;
        cast->symType = innerSym;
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
    if (m_collectTemplate)
        for (auto t : cands)
            m_templateFacts[&expr].candidates.push_back(t->astDecl);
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
    const PrecheckedArgs preArgs = precheckInferenceArgs(argViews, false);
    const std::vector<TypeId>& preArgTypes = preArgs.types;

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
        SymCallSite site = makeFuncCallSite(tmpl, expr, expectedType, INVALID_SYM_TYPE_ID);
        const AstTypeName* retAst = f.hasReturnType ? &f.returnType : nullptr;
        if (!tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, inferArgTypes, retAst, expectedType, explicitArgs, inferred)) {
            if (explicitArgs.empty() && varargIdx < 0) {
                std::unordered_set<std::string> pset;
                for (const auto& tp : f.typeParams) {
                    pset.insert(tp.name);
                }
                std::unordered_map<std::string, TypeId> partial;
                for (size_t pi = 0; pi < f.params.size() && pi < inferArgTypes.size(); ++pi) {
                    if (m_types.isValid(inferArgTypes[pi])) {
                        unifyTypeName(f.params[pi].type, inferArgTypes[pi], pset, partial);
                    }
                }
                if (retAst != nullptr && m_types.isValid(expectedType)) {
                    unifyTypeName(*retAst, expectedType, pset, partial);
                }
                for (size_t ai = 0; ai < argViews.size(); ++ai) {
                    size_t pi = argViews[ai].name.empty() ? ai : f.params.size();
                    if (!argViews[ai].name.empty()) {
                        for (size_t j = 0; j < f.params.size(); ++j) {
                            if (f.params[j].name == argViews[ai].name) {
                                pi = j;
                                break;
                            }
                        }
                    }
                    if (pi < f.params.size() && argViews[ai].value && argViews[ai].value->kind == AstExpr::Kind::Lambda && f.params[pi].type.isFuncType) {
                        GenericTypeArgScope pscope{partial};
                        m_typeParamStack.push_back(pscope);
                        std::vector<TypeId> lamExpParams;
                        bool isRecvLam = f.params[pi].type.isReceiverFuncType && f.params[pi].type.receiverType != nullptr;
                        bool paramsOk = true;
                        {
                            bool savedCollect = m_collectTemplate;
                            m_collectTemplate = false;
                            if (isRecvLam) {
                                size_t se = m_diag.items().size();
                                TypeId rt = resolveTypeName(*f.params[pi].type.receiverType, tmpl.sourceFile);
                                if (m_diag.items().size() != se || !m_types.isValid(rt)) {
                                    m_diag.truncate(se);
                                    paramsOk = false;
                                } else {
                                    lamExpParams.push_back(rt);
                                }
                            }
                            for (const auto& fp : f.params[pi].type.funcParamTypes) {
                                size_t se = m_diag.items().size();
                                TypeId pt = resolveTypeName(fp, tmpl.sourceFile);
                                if (m_diag.items().size() != se || !m_types.isValid(pt)) {
                                    m_diag.truncate(se);
                                    paramsOk = false;
                                    break;
                                }
                                lamExpParams.push_back(pt);
                            }
                            m_collectTemplate = savedCollect;
                        }
                        m_typeParamStack.pop_back();
                        if (paramsOk) {
                            size_t se = m_diag.items().size();
                            auto lamHir = checkLambdaExpr(*argViews[ai].value, INVALID_TYPE_ID, argViews[ai].implicitLabel, f.isInline && !f.params[pi].isNoinline, f.params[pi].isCrossinline, &lamExpParams, isRecvLam,
                                                          trialLambdaSym(site, argViews, preArgs, tmpl, f.params[pi].type), f.params[pi].type.isSuspend);
                            if (m_diag.items().size() == se && m_types.isValid(lamHir->type)) {
                                inferArgTypes[pi] = lamHir->type;
                                site.lambdaSyms.emplace_back(static_cast<uint32_t>(pi), symTypeOf(*lamHir));
                            } else if (cands.size() == 1 && m_diag.items().size() > se) {
                                // 单候选泛型函数的 Lambda 参数形参已全确定，保留其真实诊断以免被泛化为“无法推导类型参数”
                                auto err = std::make_unique<HirExpr>();
                                err->loc = expr.loc;
                                err->type = m_types.invalidType();
                                return err;
                            } else {
                                m_diag.truncate(se);
                            }
                        }
                    } else if (pi < f.params.size() && argViews[ai].value && !f.params[pi].type.isFuncType && f.params[pi].type.typeArgs.empty() && !f.params[pi].type.isNullable && pset.count(f.params[pi].type.name) > 0 &&
                               partial.find(f.params[pi].type.name) == partial.end()) {
                        if (argViews[ai].value->kind == AstExpr::Kind::Lambda) {
                            bool allTyped = true;
                            for (const auto& lp : argViews[ai].value->lambdaParams) {
                                if (!lp.hasTypeAnnot) {
                                    allTyped = false;
                                    break;
                                }
                            }
                            if (allTyped) {
                                size_t se = m_diag.items().size();
                                auto lamHir = checkLambdaExpr(*argViews[ai].value, INVALID_TYPE_ID, argViews[ai].implicitLabel, f.isInline, f.params[pi].isCrossinline);
                                if (m_diag.items().size() == se && m_types.isValid(lamHir->type)) {
                                    TypeId inferredLamType = lamHir->type;
                                    if (isStdFfiNativeCallbackFunc(tmpl) && m_types.get(inferredLamType).kind == TypeKind::Function && m_types.get(inferredLamType).funcReturnType == m_types.nothingType()) {
                                        const auto& fti = m_types.get(inferredLamType);
                                        inferredLamType = m_types.internFunction(fti.funcParamTypes, m_types.unitType(), fti.isReceiverFunc, fti.isSuspend);
                                    }
                                    inferArgTypes[pi] = inferredLamType;
                                    site.lambdaSyms.emplace_back(static_cast<uint32_t>(pi), symTypeOf(*lamHir));
                                } else if (cands.size() == 1 && m_diag.items().size() > se && (!argViews[ai].value->lambdaParams.empty() || argViews[ai].value->hasExplicitArrow)) {
                                    auto err = std::make_unique<HirExpr>();
                                    err->loc = expr.loc;
                                    err->type = m_types.invalidType();
                                    return err;
                                } else {
                                    m_diag.truncate(se);
                                }
                            }
                        } else if (argViews[ai].value->kind == AstExpr::Kind::FuncRef) {
                            size_t se = m_diag.items().size();
                            auto refHir = checkFuncRefExpr(*argViews[ai].value, INVALID_TYPE_ID);
                            if (m_diag.items().size() == se && m_types.isValid(refHir->type)) {
                                inferArgTypes[pi] = refHir->type;
                                site.lambdaSyms.emplace_back(static_cast<uint32_t>(pi), symTypeOf(*refHir));
                            } else {
                                m_diag.truncate(se);
                            }
                        }
                    }
                }
            }
            if (!tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, inferArgTypes, retAst, expectedType, explicitArgs, inferred)) {
                if (cands.size() == 1) {
                    bool replayedArgErr = false;
                    for (size_t ai = 0; ai < argViews.size(); ++ai) {
                        if (preArgs.hadError[ai] && argViews[ai].value) {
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
        }
        if (isStdFfiNativeCallbackFunc(tmpl) && !inferred.empty()) {
            bool isSymbolicTrial = (m_proof && m_parameters.contains(inferred[0])) || (m_analyzingDemands && classifySymbolicType(inferred[0]).mentionedCallerParamMask != 0ULL) ||
                                   (m_analyzingDemands && classifySymbolicType(inferred[0]).mentionedOwnerParamMask != 0ULL);
            if (!isSymbolicTrial) {
                if (argViews.size() == 1u && m_types.isValid(preArgTypes[0]) && m_types.get(preArgTypes[0]).kind == TypeKind::Function && m_types.get(preArgTypes[0]).isReceiverFunc) {
                    diagError(m_currentFile, expr.loc, "std.ffi." + f.name + " does not support function types with receiver, got '" + m_types.nameOf(preArgTypes[0]) + "'");
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
                if (!checkNativeCallbackFuncType(inferred[0], "std.ffi." + f.name, expr.loc, m_currentFile)) {
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
            }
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
        // 值拷贝 FuncSig，防止后续闭包适配器构建或类型转换扩容 m_funcSigs 导致引用悬空
        FuncSig sig = m_funcSigs[fid];
        FuncSig callSigCopy = sig;
        for (size_t i = 0; i < inferred.size(); ++i)
            callSigCopy.typeParamBindings[f.typeParams[i].name] = inferred[i];
        if (varargIdx >= 0) {
            callSigCopy.varargParamIndex = varargIdx;
            if (static_cast<size_t>(varargIdx) < f.params.size()) {
                GenericTypeArgScope ls;
                for (size_t i = 0; i < f.typeParams.size(); ++i) {
                    ls.bindings[f.typeParams[i].name] = inferred[i];
                }
                m_typeParamStack.push_back(std::move(ls));
                {
                    bool savedCollect = m_collectTemplate;
                    m_collectTemplate = false;
                    callSigCopy.varargElemType = resolveTypeName(f.params[static_cast<size_t>(varargIdx)].type, tmpl.sourceFile);
                    m_collectTemplate = savedCollect;
                }
                m_typeParamStack.pop_back();
            }
        }
        auto argBindings = buildCallArgBindings(expr, inferred, expr.callTypeArgs);
        if (m_collectDemandBindings) {
            m_symCallArgBindings[&expr] = argBindings;
        }
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Call;
        out->loc = expr.loc;
        out->symbolId = fid;
        out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{inferred, logicalParams, std::move(argBindings)});
        out->type = sig.returnType;
        site.inferredTypeArgs = inferred;
        site.paramSyms = sig.paramSymTypes;
        prepareCallSite(site, argViews, preArgs);
        out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, sig.paramNames, sig.paramDefaults, 0u, nullptr, &callSigCopy, callArgSymsOf(site));
        std::vector<const AstFuncDecl*> candDecls;
        for (const auto* cand : cands) {
            candDecls.push_back(cand->astDecl);
        }
        out->symType = resolveCallReturnSymType(site, *out, sig.returnSymType, hasRivalByArity(candDecls, &f, argViews.size()));
        if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
            SymTypeId savedSym = out->symType;
            out = wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
            out->symType = savedSym;
            return out;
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

    const PrecheckedArgs preArgs = precheckInferenceArgs(argViews, false);
    const std::vector<TypeId>& preArgTypes = preArgs.types;

    const SymTypeId recvSym = symTypeOf(*recv);
    std::vector<std::vector<std::pair<uint32_t, SymTypeId>>> lambdaSyms(cands.size());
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
                    {
                        bool savedCollect = m_collectTemplate;
                        m_collectTemplate = false;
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
                        m_collectTemplate = savedCollect;
                    }
                    m_typeParamStack.pop_back();
                    if (paramsOk) {
                        size_t se = m_diag.items().size();
                        auto lamHir = checkLambdaExpr(*argViews[ai].value, INVALID_TYPE_ID, argViews[ai].implicitLabel, f.isInline && !f.params[ai].isNoinline, f.params[ai].isCrossinline, &lamExpParams, isRecvLam,
                                                      trialLambdaSym(makeFuncCallSite(tmpl, expr, expectedType, recvSym), argViews, preArgs, tmpl, f.params[ai].type), f.params[ai].type.isSuspend);
                        if (m_diag.items().size() == se && m_types.isValid(lamHir->type)) {
                            candPreArgs[ai] = lamHir->type;
                            lambdaSyms[ti].emplace_back(static_cast<uint32_t>(ai), symTypeOf(*lamHir));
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
        TypeId candRecv = INVALID_TYPE_ID;
        std::vector<TypeId> candParams(f.params.size(), INVALID_TYPE_ID);
        bool typesResolved = false;
        {
            bool savedCollect = m_collectTemplate;
            m_collectTemplate = false;
            candRecv = resolveTypeName(f.receiverType, tmpl.sourceFile);
            typesResolved = (m_diag.items().size() == probeDiagSaved) && m_types.isValid(candRecv);
            for (size_t pi = 0; pi < f.params.size() && typesResolved; ++pi) {
                candParams[pi] = resolveTypeName(f.params[pi].type, tmpl.sourceFile);
                if (m_diag.items().size() != probeDiagSaved || !m_types.isValid(candParams[pi])) {
                    typesResolved = false;
                }
            }
            m_collectTemplate = savedCollect;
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
    // 拷贝 FuncSig 避免 checkAndOrderCallArgs 内嵌检查 Lambda 触发 m_funcSigs 扩容使引用悬空
    FuncSig sigCopy = m_funcSigs[fid];
    for (size_t i = 0; i < chosenInferred.size(); ++i)
        sigCopy.typeParamBindings[tmpl.astDecl->typeParams[i].name] = chosenInferred[i];
    auto extArgBindings = buildCallArgBindings(expr, chosenInferred, expr.callTypeArgs);
    if (m_collectDemandBindings) {
        m_symCallArgBindings[&expr] = extArgBindings;
    }
    const auto& extDecl = *tmpl.astDecl;
    std::vector<const AstFuncDecl*> candDecls;
    for (const auto& cand : cands) {
        candDecls.push_back(cand.second->astDecl);
    }
    const bool hasRival = hasRivalByArity(candDecls, &extDecl, argViews.size());
    SymCallSite site = makeFuncCallSite(tmpl, expr, expectedType, recvSym);
    site.inferredTypeArgs = chosenInferred;
    site.lambdaSyms = std::move(lambdaSyms[chosenTi]);
    site.paramSyms = sigCopy.paramSymTypes;
    prepareCallSite(site, argViews, preArgs);
    const CallArgSyms extArgSyms = callArgSymsOf(site);
    if (!extArgSyms.params.empty()) {
        checkExprSymRelation(*recv, extArgSyms.params[0], logicalParams[0]);
    }
    if (sigCopy.isMutating) {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::MethodCall;
        out->loc = expr.loc;
        out->symbolId = fid;
        out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{chosenInferred, logicalParams, std::move(extArgBindings)});
        out->isMutatingCall = true;
        std::string errReason;
        if (!rawRecvAst || !checkLValue(*rawRecvAst, out->mutatingLValue, true, errReason)) {
            diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' on immutable or temporary value (" + errReason + ")");
        }
        out->object = std::move(recv);
        out->type = sigCopy.returnType;
        out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, sigCopy.paramNames, sigCopy.paramDefaults, 1u, nullptr, &sigCopy, extArgSyms);
        out->symType = resolveCallReturnSymType(site, *out, sigCopy.returnSymType, hasRival);
        if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
            SymTypeId savedSym = out->symType;
            out = wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
            out->symType = savedSym;
            return out;
        }
        return out;
    }
    auto ordered = checkAndOrderCallArgs(argViews, logicalParams, sigCopy.paramNames, sigCopy.paramDefaults, 1u, nullptr, &sigCopy, extArgSyms);
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Call;
    out->loc = expr.loc;
    out->symbolId = fid;
    out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{chosenInferred, logicalParams, std::move(extArgBindings)});
    out->type = sigCopy.returnType;
    out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(std::move(recv), sigCopy.paramTypes[0], expr.loc, nullptr)});
    for (auto& a : ordered) {
        out->callArgs.push_back(std::move(a));
    }
    out->symType = resolveCallReturnSymType(site, *out, sigCopy.returnSymType, hasRival);
    if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
        SymTypeId savedSym = out->symType;
        out = wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
        out->symType = savedSym;
        return out;
    }
    return out;
}

bool TypeChecker::isStdFfiMemScopeType(TypeId tid) const {
    if (!m_types.isValid(tid)) {
        return false;
    }
    TypeId base = m_types.canonicalOf(m_types.unwrapNullable(tid));
    auto sit = m_structs.find(base);
    if (sit == m_structs.end()) {
        return false;
    }
    const TypeInfo& ti = m_types.get(base);
    return sit->second.ownerModule == "std" && sit->second.ownerNamespace == "std.ffi" && (ti.name == "MemScope" || ti.name == "std.ffi.MemScope");
}

bool TypeChecker::checkMemScopePinArgType(TypeId elemOrValType, const std::string& methodName, const SourceLoc& loc) {
    if (!m_types.isValid(elemOrValType) || !isExternalCompatibleValueType(elemOrValType, true)) {
        std::string got = m_types.isValid(elemOrValType) ? m_types.nameOf(elemOrValType) : "<unknown>";
        diagError(m_currentFile, loc, "std.ffi.MemScope." + methodName + " requires an external-compatible value type, got '" + got + "'");
        return false;
    }
    return true;
}

bool TypeChecker::isStdFfiNativeCallbackType(const GenericTypeTemplate& tmpl) const {
    return tmpl.ownerModule == "std" && tmpl.ownerNamespace == "std.ffi" && tmpl.name == "NativeCallback";
}

bool TypeChecker::isStdFfiNativeCallbackFunc(const GenericFuncTemplate& tmpl) const {
    return tmpl.ownerModule == "std" && tmpl.ownerNamespace == "std.ffi" && tmpl.astDecl != nullptr && (tmpl.astDecl->name == "nativeCallback" || tmpl.astDecl->name == "tryNativeCallback");
}

bool TypeChecker::checkNativeCallbackFuncType(TypeId fnTid, const std::string& apiName, const SourceLoc& loc, const std::string& file) {
    if (!m_types.isValid(fnTid)) {
        return false;
    }
    if (m_types.isNullable(fnTid)) {
        diagError(file, loc, apiName + " requires a non-nullable function type, got '" + m_types.nameOf(fnTid) + "'");
        return false;
    }
    const TypeInfo& fti = m_types.get(fnTid);
    if (fti.kind != TypeKind::Function) {
        diagError(file, loc, apiName + " requires a non-nullable function type, got '" + m_types.nameOf(fnTid) + "'");
        return false;
    }
    if (fti.isSuspend) {
        diagError(file, loc, apiName + " does not support 'suspend' function types, got '" + m_types.nameOf(fnTid) + "'");
        return false;
    }
    if (fti.isReceiverFunc) {
        diagError(file, loc, apiName + " does not support function types with receiver, got '" + m_types.nameOf(fnTid) + "'");
        return false;
    }
    if (fti.funcParamTypes.size() > 24u) {
        diagError(file, loc, apiName + " function type exceeds maximum of 24 parameters (got " + std::to_string(fti.funcParamTypes.size()) + ")");
        return false;
    }
    for (size_t pi = 0; pi < fti.funcParamTypes.size(); ++pi) {
        TypeId pt = fti.funcParamTypes[pi];
        if (!m_types.isValid(pt)) {
            return false;
        }
        if (m_types.get(pt).kind == TypeKind::InlineArray) {
            diagError(file, loc, apiName + " parameter #" + std::to_string(pi) + " cannot pass 'InlineArray' by value; pass 'NInt' pointer instead");
            return false;
        }
        if (!isExternalCompatibleValueType(pt, false)) {
            diagError(file, loc, apiName + " parameter #" + std::to_string(pi) + " type '" + m_types.nameOf(pt) + "' is not an external-compatible value type");
            return false;
        }
        if (m_types.get(pt).kind == TypeKind::Struct && m_types.sizeOf(pt) > 16u) {
            diagError(file, loc, apiName + " by-value struct parameter #" + std::to_string(pi) + " '" + m_types.nameOf(pt) + "' (" + std::to_string(m_types.sizeOf(pt)) + " bytes) exceeds 16-byte limit");
            return false;
        }
    }
    TypeId rt = fti.funcReturnType;
    if (!m_types.isValid(rt)) {
        return false;
    }
    if (rt != m_types.unitType()) {
        if (m_types.get(rt).kind == TypeKind::InlineArray) {
            diagError(file, loc, apiName + " return type cannot pass 'InlineArray' by value");
            return false;
        }
        if (!isExternalCompatibleValueType(rt, false)) {
            diagError(file, loc, apiName + " return type '" + m_types.nameOf(rt) + "' is not an external-compatible value type or 'Unit'");
            return false;
        }
        if (m_types.get(rt).kind == TypeKind::Struct && m_types.sizeOf(rt) > 16u) {
            diagError(file, loc, apiName + " by-value struct return type '" + m_types.nameOf(rt) + "' (" + std::to_string(m_types.sizeOf(rt)) + " bytes) exceeds 16-byte limit");
            return false;
        }
    }
    return true;
}

void TypeChecker::checkMemberOrCtorVisibility(const StructMeta& meta, const FuncSig& sig, const std::string& label, const SourceLoc& loc) {
    if (sig.visibility == AstVisibility::Private) {
        bool sameType = isSameOrNestedTypeAccess(meta.typeId);
        const FileScope* curFs = currentFileScope();
        // private top-level/nested class 的主构造器继承类本身的文件级可见性，同文件内允许构造
        bool sameFilePrimaryCtor = (sig.isCtor && sig.id == meta.primaryCtorFuncId && meta.visibility == AstVisibility::Private && curFs != nullptr && curFs->fileId == meta.ownerFileId);
        if (!sameType && !sameFilePrimaryCtor) {
            diagError(m_currentFile, loc, "cannot access private " + label);
        }
    } else if (sig.visibility == AstVisibility::Internal && meta.isDep) {
        const FileScope* curFs = currentFileScope();
        if (curFs != nullptr && !meta.ownerModule.empty() && meta.ownerModule != curFs->moduleName) {
            diagError(m_currentFile, loc, "cannot access internal " + label + " from another module");
        }
    }
    checkPublicInlineAccess(sig.visibility, sig.isPublishedApi, label, loc);
}

std::unique_ptr<HirExpr> TypeChecker::tryResolveGenericMethodCall(const AstExpr& expr, TypeId recvType, std::unique_ptr<HirExpr>& recv, const std::string& mName, const std::vector<AstCallArgView>& argViews, const AstExpr* rawRecvAst,
                                                                  TypeId expectedType, const EnclosingThisCtx* implicitThisCtx) {
    if (!recv || !m_types.isValid(recvType)) {
        return nullptr;
    }
    auto sit = m_structs.find(recvType);
    if (sit == m_structs.end()) {
        return nullptr;
    }
    const auto& meta = sit->second;
    auto git = meta.genericMethods.find(mName);
    if (git == meta.genericMethods.end() || git->second.empty()) {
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

    const PrecheckedArgs preArgs = precheckInferenceArgs(argViews, false);
    const std::vector<TypeId>& preArgTypes = preArgs.types;

    const SymTypeId recvSym = symTypeOf(*recv);
    std::vector<std::vector<std::pair<uint32_t, SymTypeId>>> lambdaSyms(git->second.size());
    size_t bestTi = git->second.size();
    int bestScore = -1000000;
    std::vector<TypeId> bestInferred;
    size_t fallbackTi = git->second.size();
    std::vector<TypeId> fallbackInferred;

    for (size_t ti = 0; ti < git->second.size(); ++ti) {
        const auto& tmpl = git->second[ti];
        if (tmpl.astDecl == nullptr) {
            continue;
        }
        const auto& f = *tmpl.astDecl;
        if (argViews.size() > f.params.size()) {
            continue;
        }
        std::vector<TypeId> candPreArgs = preArgTypes;
        std::vector<TypeId> inferred;
        const AstTypeName* retAst = f.hasReturnType ? &f.returnType : nullptr;

        GenericTypeArgScope outerScope;
        for (const auto& [k, v] : meta.typeParamBindings) {
            outerScope.bindings[k] = v;
        }
        m_typeParamStack.push_back(std::move(outerScope));
        bool inferredOk = tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, candPreArgs, retAst, expectedType, explicitArgs, inferred);
        if (!inferredOk) {
            std::unordered_set<std::string> pset;
            for (const auto& tp : f.typeParams) {
                pset.insert(tp.name);
            }
            std::unordered_map<std::string, TypeId> partial;
            for (size_t ai = 0; ai < f.params.size() && ai < candPreArgs.size(); ++ai) {
                if (m_types.isValid(candPreArgs[ai])) {
                    unifyTypeName(f.params[ai].type, candPreArgs[ai], pset, partial);
                }
            }
            for (size_t ai = 0; ai < f.params.size() && ai < argViews.size(); ++ai) {
                if (argViews[ai].value && argViews[ai].value->kind == AstExpr::Kind::Lambda && f.params[ai].type.isFuncType) {
                    GenericTypeArgScope pscope{partial};
                    m_typeParamStack.push_back(pscope);
                    std::vector<TypeId> lamExpParams;
                    bool isRecvLam = f.params[ai].type.isReceiverFuncType && f.params[ai].type.receiverType != nullptr;
                    bool paramsOk = true;
                    {
                        bool savedCollect = m_collectTemplate;
                        m_collectTemplate = false;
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
                        m_collectTemplate = savedCollect;
                    }
                    m_typeParamStack.pop_back();
                    if (paramsOk) {
                        size_t se = m_diag.items().size();
                        auto lamHir = checkLambdaExpr(*argViews[ai].value, INVALID_TYPE_ID, argViews[ai].implicitLabel, f.isInline && !f.params[ai].isNoinline, f.params[ai].isCrossinline, &lamExpParams, isRecvLam,
                                                      trialLambdaSym(makeFuncCallSite(tmpl, expr, expectedType, recvSym), argViews, preArgs, tmpl, f.params[ai].type), f.params[ai].type.isSuspend);
                        if (m_diag.items().size() == se && m_types.isValid(lamHir->type)) {
                            candPreArgs[ai] = lamHir->type;
                            lambdaSyms[ti].emplace_back(static_cast<uint32_t>(ai), symTypeOf(*lamHir));
                        } else {
                            m_diag.truncate(se);
                        }
                    }
                }
            }
            inferredOk = tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, candPreArgs, retAst, expectedType, explicitArgs, inferred);
        }
        if (!inferredOk) {
            m_typeParamStack.pop_back();
            continue;
        }

        GenericTypeArgScope probeScope;
        for (const auto& [k, v] : meta.typeParamBindings) {
            probeScope.bindings[k] = v;
        }
        for (size_t k = 0; k < f.typeParams.size() && k < inferred.size(); ++k) {
            probeScope.bindings[f.typeParams[k].name] = inferred[k];
        }
        m_typeParamStack.push_back(std::move(probeScope));
        size_t probeDiagSaved = m_diag.items().size();
        std::vector<TypeId> candParams(f.params.size(), INVALID_TYPE_ID);
        bool typesResolved = true;
        {
            bool savedCollect = m_collectTemplate;
            m_collectTemplate = false;
            for (size_t pi = 0; pi < f.params.size(); ++pi) {
                candParams[pi] = resolveTypeName(f.params[pi].type, tmpl.sourceFile);
                if (m_diag.items().size() != probeDiagSaved || !m_types.isValid(candParams[pi])) {
                    typesResolved = false;
                    break;
                }
            }
            m_collectTemplate = savedCollect;
        }
        m_diag.truncate(probeDiagSaved);
        m_typeParamStack.pop_back();
        m_typeParamStack.pop_back();
        if (!typesResolved) {
            continue;
        }
        if (fallbackTi == git->second.size()) {
            fallbackTi = ti;
            fallbackInferred = inferred;
        }

        int score = 20;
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
        if (bestTi == git->second.size() || score > bestScore) {
            bestTi = ti;
            bestScore = score;
            bestInferred = std::move(inferred);
        }
    }

    size_t chosenTi = (bestTi < git->second.size()) ? bestTi : fallbackTi;
    if (chosenTi >= git->second.size()) {
        return nullptr;
    }
    if (m_collectTemplate)
        for (auto& candidate : git->second)
            m_templateFacts[&expr].candidates.push_back(candidate.astDecl);
    const auto& tmpl = git->second[chosenTi];
    std::vector<TypeId> chosenInferred = (bestTi < git->second.size()) ? std::move(bestInferred) : std::move(fallbackInferred);
    if (isStdFfiMemScopeType(recvType) && (mName == "pin" || mName == "pinValue") && !chosenInferred.empty()) {
        if (!checkMemScopePinArgType(chosenInferred[0], mName, expr.loc)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
    }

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

    if (!m_funcChecked[fid] && m_funcSigs[fid].astDecl != nullptr) {
        bool savedInGen = m_inGenericInstantiation;
        m_inGenericInstantiation = true;
        checkFunction(fid, *m_hirMod);
        m_inGenericInstantiation = savedInGen;
    }
    // 拷贝 FuncSig 防止 checkAndOrderCallArgs 过程中 m_funcSigs 扩容引起引用悬空
    FuncSig sigCopy = m_funcSigs[fid];
    for (size_t i = 0; i < chosenInferred.size(); ++i)
        sigCopy.typeParamBindings[tmpl.astDecl->typeParams[i].name] = chosenInferred[i];
    checkMemberOrCtorVisibility(meta, sigCopy, "method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'", expr.loc);

    auto mArgBindings = buildCallArgBindings(expr, chosenInferred, expr.callTypeArgs);
    if (m_collectDemandBindings) {
        m_symCallArgBindings[&expr] = mArgBindings;
    }
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::MethodCall;
    out->loc = expr.loc;
    out->symbolId = fid;
    out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{chosenInferred, logicalParams, std::move(mArgBindings)});
    out->isMutatingCall = sigCopy.isMutating;
    if (sigCopy.isMutating) {
        if (implicitThisCtx != nullptr) {
            bool crossed = hasCrossedBarrierForScope(implicitThisCtx->scopeIdx);
            if (!implicitThisCtx->isClass && (implicitThisCtx->isMutating || implicitThisCtx->isCtorOrInit) && crossed) {
                diagError(m_currentFile, expr.loc, "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration");
            }
            if (!implicitThisCtx->isClass && ((!implicitThisCtx->isMutating && !implicitThisCtx->isCtorOrInit) || crossed)) {
                diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' from non-mutating method or captured closure");
            }
            out->mutatingLValue.rootKind = (!implicitThisCtx->isParam) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
            out->mutatingLValue.rootId = (!implicitThisCtx->isParam) ? implicitThisCtx->localId : 0u;
            out->mutatingLValue.rootType = implicitThisCtx->structType;
        } else {
            std::string errReason;
            if (!rawRecvAst || !checkLValue(*rawRecvAst, out->mutatingLValue, true, errReason)) {
                diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' on immutable or temporary value (" + errReason + ")");
            } else if (out->mutatingLValue.rootKind == HirLValue::RootKind::Local) {
                m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->mutatingLValue.rootId);
            } else if (out->mutatingLValue.rootKind == HirLValue::RootKind::This) {
                m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
            }
        }
    }
    out->object = std::move(recv);
    out->type = sigCopy.returnType;
    const auto& md = *tmpl.astDecl;
    std::vector<const AstFuncDecl*> candDecls;
    for (const auto& cand : git->second) {
        candDecls.push_back(cand.astDecl);
    }
    SymCallSite site = makeFuncCallSite(tmpl, expr, expectedType, symTypeOf(*out->object));
    site.inferredTypeArgs = chosenInferred;
    site.lambdaSyms = std::move(lambdaSyms[chosenTi]);
    site.paramSyms = sigCopy.paramSymTypes;
    prepareCallSite(site, argViews, preArgs);
    const bool hasRival = hasRivalByArity(candDecls, &md, argViews.size());
    out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, sigCopy.paramNames, sigCopy.paramDefaults, 1u, nullptr, &sigCopy, callArgSymsOf(site));
    out->symType = resolveCallReturnSymType(site, *out, sigCopy.returnSymType, hasRival);
    if (usedSharing && m_types.isValid(logicalRet) && logicalRet != out->type) {
        SymTypeId savedSym = out->symType;
        out = wrapUncheckedRefCastIfNeeded(std::move(out), logicalRet);
        out->symType = savedSym;
        return out;
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::resolveGenericMethodRefExpr(const AstExpr& expr, TypeId recvType, std::unique_ptr<HirExpr>* recvHirPtr, const StructMeta& meta, const std::string& mName, bool isUnbound,
                                                                  const std::vector<TypeId>& expParams, TypeId expRet, bool hasFnExp, TypeId expectedType) {
    auto git = meta.genericMethods.find(mName);
    if (git == meta.genericMethods.end() || git->second.empty()) {
        return nullptr;
    }
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    };
    if (!hasFnExp) {
        if (isStdFfiMemScopeType(recvType) && (mName == "pin" || mName == "pinValue")) {
            diagError(m_currentFile, expr.loc, "cannot create reference to 'std.ffi.MemScope." + mName + "' without an explicit external-compatible function type");
        } else {
            diagError(m_currentFile, expr.loc, "cannot infer type arguments for generic method reference '" + mName + "'; provide an explicit function type");
        }
        return errOut();
    }

    std::vector<TypeId> methodExpParams;
    if (isUnbound && !meta.isSingleton) {
        if (expParams.empty() || expParams[0] != recvType) {
            diagError(m_currentFile, expr.loc, "no matching overload for method reference '" + m_types.nameOf(recvType) + "::" + mName + "'");
            return errOut();
        }
        methodExpParams.assign(expParams.begin() + 1, expParams.end());
    } else {
        methodExpParams = expParams;
    }

    struct MatchCand {
        size_t ti = 0;
        int score = 0;
        std::vector<TypeId> inferred;
    };
    std::vector<MatchCand> matches;
    for (size_t ti = 0; ti < git->second.size(); ++ti) {
        const auto& tmpl = git->second[ti];
        if (tmpl.astDecl == nullptr) {
            continue;
        }
        const auto& f = *tmpl.astDecl;
        if (f.params.size() != methodExpParams.size()) {
            continue;
        }
        GenericTypeArgScope outerScope;
        for (const auto& [k, v] : meta.typeParamBindings) {
            outerScope.bindings[k] = v;
        }
        m_typeParamStack.push_back(std::move(outerScope));
        std::vector<TypeId> inferred;
        const AstTypeName* retAst = f.hasReturnType ? &f.returnType : nullptr;
        bool ok = tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, methodExpParams, retAst, expRet, {}, inferred);
        if (!ok) {
            m_typeParamStack.pop_back();
            continue;
        }
        GenericTypeArgScope probeScope;
        for (const auto& [k, v] : meta.typeParamBindings) {
            probeScope.bindings[k] = v;
        }
        for (size_t k = 0; k < f.typeParams.size() && k < inferred.size(); ++k) {
            probeScope.bindings[f.typeParams[k].name] = inferred[k];
        }
        m_typeParamStack.push_back(std::move(probeScope));
        size_t probeDiag = m_diag.items().size();
        std::vector<TypeId> candParams(f.params.size(), INVALID_TYPE_ID);
        bool resolved = true;
        TypeId candRet = INVALID_TYPE_ID;
        {
            bool savedCollect = m_collectTemplate;
            m_collectTemplate = false;
            for (size_t pi = 0; pi < f.params.size(); ++pi) {
                candParams[pi] = resolveTypeName(f.params[pi].type, tmpl.sourceFile);
                if (m_diag.items().size() != probeDiag || !m_types.isValid(candParams[pi])) {
                    resolved = false;
                    break;
                }
            }
            if (resolved) {
                candRet = f.hasReturnType ? resolveTypeName(f.returnType, tmpl.sourceFile) : (!f.isExprBody ? m_types.unitType() : expRet);
                if (m_diag.items().size() != probeDiag) {
                    resolved = false;
                }
            }
            m_collectTemplate = savedCollect;
        }
        m_diag.truncate(probeDiag);
        m_typeParamStack.pop_back();
        m_typeParamStack.pop_back();
        if (!resolved) {
            continue;
        }

        bool paramsMatch = true;
        int score = 0;
        for (size_t pi = 0; pi < candParams.size(); ++pi) {
            if (methodExpParams[pi] == candParams[pi]) {
                score += 20;
            } else if (m_types.isSubtype(methodExpParams[pi], candParams[pi])) {
                score += 10;
            } else {
                paramsMatch = false;
                break;
            }
        }
        if (!paramsMatch) {
            continue;
        }
        if (m_types.isValid(expRet) && m_types.isValid(candRet)) {
            if (expRet == m_types.unitType()) {
                if (candRet != m_types.unitType() && candRet != m_types.nothingType()) {
                    continue;
                }
            } else if (candRet != expRet && !m_types.isSubtype(candRet, expRet)) {
                continue;
            }
        }
        if (hasFnExp && f.isSuspend != m_types.get(unwrapFunExpected(expectedType)).isSuspend) {
            continue;
        }
        matches.push_back(MatchCand{ti, score, std::move(inferred)});
    }
    if (matches.empty()) {
        diagError(m_currentFile, expr.loc, "no matching overload for method reference '" + mName + "'");
        return errOut();
    }
    int maxScore = matches[0].score;
    for (const auto& m : matches) {
        if (m.score > maxScore) {
            maxScore = m.score;
        }
    }
    std::vector<MatchCand> best;
    for (auto& m : matches) {
        if (m.score == maxScore) {
            best.push_back(std::move(m));
        }
    }
    if (best.size() > 1) {
        diagError(m_currentFile, expr.loc, "overload resolution ambiguity for method reference '" + mName + "'");
        return errOut();
    }
    const auto& chosen = best[0];
    if (isStdFfiMemScopeType(recvType) && (mName == "pin" || mName == "pinValue") && !chosen.inferred.empty()) {
        if (!checkMemScopePinArgType(chosen.inferred[0], mName, expr.loc)) {
            return errOut();
        }
    }

    const auto& tmpl = git->second[chosen.ti];
    bool usedSharing = false;
    TypeId logicalRet = INVALID_TYPE_ID;
    std::vector<TypeId> logicalParams;
    uint32_t fid = instantiateGenericFunc(tmpl, chosen.ti, chosen.inferred, expr.loc, usedSharing, logicalRet, logicalParams);
    if (fid == INVALID_LIR_ID) {
        return errOut();
    }
    if (!m_funcChecked[fid] && m_funcSigs[fid].astDecl != nullptr) {
        bool savedInGen = m_inGenericInstantiation;
        m_inGenericInstantiation = true;
        checkFunction(fid, *m_hirMod);
        m_inGenericInstantiation = savedInGen;
    }
    // 值拷贝 FuncSig，防止后续闭包适配器构建或类型转换扩容 m_funcSigs 导致引用悬空
    FuncSig sig = m_funcSigs[fid];
    checkMemberOrCtorVisibility(meta, sig, "method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'", expr.loc);
    if (sig.isMutating) {
        diagError(m_currentFile, expr.loc, "cannot create function reference to 'mutating fun " + mName + "'");
        return errOut();
    }

    auto makeFnAdapter = [&](const std::vector<TypeId>& userParams, const std::vector<std::string>& userParamNames, TypeId retType, TypeId envClsId, std::vector<std::unique_ptr<HirExpr>> envInits,
                             auto&& buildCallNode) -> std::unique_ptr<HirExpr> {
        auto fn = makeNestedFunction(0u, expr.loc);
        uint32_t lamNum = m_nextLambdaId++;
        fn->name = "__fref_" + std::to_string(lamNum);
        fn->isFunctionReference = true;
        fn->isExprBody = true;
        fn->isClosureEntry = true;
        fn->isSuspend = sig.isSuspend;
        fn->returnType = retType;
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
        out->type = m_types.internFunction(userParams, retType, false, sig.isSuspend);
        out->closureFunc = std::move(fn);
        out->closureEnvType = envClsId;
        out->closureCaptureExprs = std::move(envInits);
        attachFuncRefSym(*out, INVALID_SYM_TYPE_ID, expectedType);
        if (m_types.isValid(expectedType) && m_types.isNullable(expectedType) && out->type != expectedType && m_types.isSubtype(out->type, expectedType)) {
            out = coerceExprToType(std::move(out), expectedType, expr.loc, nullptr);
        }
        return out;
    };

    if (isUnbound) {
        std::vector<TypeId> up;
        std::vector<std::string> upn;
        if (!meta.isSingleton) {
            up.push_back(recvType);
            upn.push_back("self");
        }
        up.insert(up.end(), methodExpParams.begin(), methodExpParams.end());
        upn.insert(upn.end(), sig.paramNames.begin() + 1, sig.paramNames.end());
        TypeId retT = m_types.isValid(logicalRet) ? logicalRet : sig.returnType;
        return makeFnAdapter(up, upn, retT, INVALID_TYPE_ID, {}, [&](TypeId) {
            std::unique_ptr<HirExpr> rExpr;
            if (meta.isSingleton) {
                auto sing = std::make_unique<HirExpr>();
                sing->kind = HirExpr::Kind::GetSingleton;
                sing->loc = expr.loc;
                sing->symbolId = meta.singletonId;
                sing->type = recvType;
                rExpr = std::move(sing);
            } else {
                auto rRef = std::make_unique<HirExpr>();
                rRef->kind = HirExpr::Kind::ParamRef;
                rRef->loc = expr.loc;
                rRef->symbolId = 1u;
                rRef->type = recvType;
                rExpr = std::move(rRef);
            }
            auto mRefBindings = buildCallArgBindings(expr, chosen.inferred, {});
            if (m_collectDemandBindings) {
                m_symCallArgBindings[&expr] = mRefBindings;
            }
            auto call = std::make_unique<HirExpr>();
            call->kind = HirExpr::Kind::MethodCall;
            call->loc = expr.loc;
            call->symbolId = sig.id;
            call->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{chosen.inferred, logicalParams, std::move(mRefBindings)});
            call->type = sig.returnType;
            call->object = std::move(rExpr);
            size_t argBaseParamIdx = meta.isSingleton ? 1u : 2u;
            for (size_t pi = 1; pi < sig.paramTypes.size(); ++pi) {
                auto pRef = std::make_unique<HirExpr>();
                pRef->kind = HirExpr::Kind::ParamRef;
                pRef->loc = expr.loc;
                pRef->symbolId = static_cast<uint32_t>(argBaseParamIdx + (pi - 1));
                pRef->type = methodExpParams[pi - 1];
                call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), coerceExprToType(std::move(pRef), sig.paramTypes[pi], expr.loc, nullptr)});
            }
            if (usedSharing && m_types.isValid(logicalRet) && logicalRet != sig.returnType) {
                return wrapUncheckedRefCastIfNeeded(std::move(call), logicalRet);
            }
            return call;
        });
    }

    uint32_t envNum = m_nextLambdaId++;
    TypeId envClsId = m_types.reserveClosureEnv("$Env_fref_" + std::to_string(envNum), "__Env_fref_" + std::to_string(envNum));
    m_types.finalizeClassLayout(envClsId, {StructFieldInfo{"__recv", recvType, 0u, 0u, true, false}});
    m_types.refreshCompositeLayouts();
    std::vector<HirCaptureIdentity> capIds;
    std::vector<std::unique_ptr<HirExpr>> envInits;
    if (recvHirPtr != nullptr) {
        std::vector<CaptureOrigin> recvOrigins;
        collectExprCaptureOrigins(recvHirPtr->get(), recvOrigins);
        capIds.reserve(recvOrigins.size());
        for (const auto& o : recvOrigins) {
            capIds.push_back(makeHirCaptureIdentity(o));
        }
        envInits.push_back(std::move(*recvHirPtr));
    }
    std::vector<std::string> upn(sig.paramNames.begin() + 1, sig.paramNames.end());
    TypeId retT = m_types.isValid(logicalRet) ? logicalRet : sig.returnType;
    auto adapterExpr = makeFnAdapter(methodExpParams, upn, retT, envClsId, std::move(envInits), [&](TypeId envParamType) {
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
        auto mRefBindings = buildCallArgBindings(expr, chosen.inferred, {});
        if (m_collectDemandBindings) {
            m_symCallArgBindings[&expr] = mRefBindings;
        }
        auto call = std::make_unique<HirExpr>();
        call->kind = HirExpr::Kind::MethodCall;
        call->loc = expr.loc;
        call->symbolId = sig.id;
        call->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{chosen.inferred, logicalParams, std::move(mRefBindings)});
        call->type = sig.returnType;
        call->object = std::move(recvGet);
        for (size_t pi = 1; pi < sig.paramTypes.size(); ++pi) {
            auto pRef = std::make_unique<HirExpr>();
            pRef->kind = HirExpr::Kind::ParamRef;
            pRef->loc = expr.loc;
            pRef->symbolId = static_cast<uint32_t>(1u + (pi - 1));
            pRef->type = methodExpParams[pi - 1];
            call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), coerceExprToType(std::move(pRef), sig.paramTypes[pi], expr.loc, nullptr)});
        }
        if (usedSharing && m_types.isValid(logicalRet) && logicalRet != sig.returnType) {
            return wrapUncheckedRefCastIfNeeded(std::move(call), logicalRet);
        }
        return call;
    });
    if (adapterExpr != nullptr && adapterExpr->closureFunc != nullptr) {
        adapterExpr->closureFunc->captureIdentities = std::move(capIds);
    }
    return adapterExpr;
}

std::unique_ptr<HirExpr> TypeChecker::resolveGenericTopLevelFuncRefExpr(const AstExpr& expr, const std::string& name, const std::vector<TypeId>& expParams, TypeId expRet, bool hasFnExp, TypeId expectedType) {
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
    if (m_collectTemplate) {
        for (const auto* t : cands) {
            m_templateFacts[&expr].candidates.push_back(t->astDecl);
        }
    }
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    };
    if (!hasFnExp) {
        if (!cands.empty() && isStdFfiNativeCallbackFunc(*cands[0])) {
            diagError(m_currentFile, expr.loc, "cannot create reference to 'std.ffi." + cands[0]->astDecl->name + "' without an explicit external-compatible function type");
        } else {
            diagError(m_currentFile, expr.loc, "cannot infer type arguments for generic function reference '::" + name + "'; provide an explicit function type");
        }
        return errOut();
    }

    struct MatchCand {
        size_t ti = 0;
        int score = 0;
        std::vector<TypeId> inferred;
    };
    std::vector<MatchCand> matches;
    for (size_t ti = 0; ti < cands.size(); ++ti) {
        const auto& tmpl = *cands[ti];
        const auto& f = *tmpl.astDecl;
        if (f.params.size() != expParams.size()) {
            continue;
        }
        std::vector<TypeId> inferred;
        const AstTypeName* retAst = f.hasReturnType ? &f.returnType : nullptr;
        if (!tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, expParams, retAst, expRet, {}, inferred)) {
            continue;
        }
        if (cands.size() == 1u && isStdFfiNativeCallbackFunc(tmpl) && !inferred.empty()) {
            if (!checkNativeCallbackFuncType(inferred[0], "std.ffi." + f.name, expr.loc, m_currentFile)) {
                return errOut();
            }
        }
        GenericTypeArgScope probeScope;
        for (size_t k = 0; k < f.typeParams.size() && k < inferred.size(); ++k) {
            probeScope.bindings[f.typeParams[k].name] = inferred[k];
        }
        m_typeParamStack.push_back(std::move(probeScope));
        size_t probeDiag = m_diag.items().size();
        std::vector<TypeId> candParams(f.params.size(), INVALID_TYPE_ID);
        bool resolved = true;
        TypeId candRet = INVALID_TYPE_ID;
        {
            bool savedCollect = m_collectTemplate;
            m_collectTemplate = false;
            for (size_t pi = 0; pi < f.params.size(); ++pi) {
                candParams[pi] = resolveTypeName(f.params[pi].type, tmpl.sourceFile);
                if (m_diag.items().size() != probeDiag || !m_types.isValid(candParams[pi])) {
                    resolved = false;
                    break;
                }
            }
            if (resolved) {
                candRet = f.hasReturnType ? resolveTypeName(f.returnType, tmpl.sourceFile) : (!f.isExprBody ? m_types.unitType() : expRet);
                if (m_diag.items().size() != probeDiag) {
                    resolved = false;
                }
            }
            m_collectTemplate = savedCollect;
        }
        m_diag.truncate(probeDiag);
        m_typeParamStack.pop_back();
        if (!resolved) {
            continue;
        }
        bool paramsMatch = true;
        int score = 0;
        for (size_t pi = 0; pi < candParams.size(); ++pi) {
            if (expParams[pi] == candParams[pi]) {
                score += 20;
            } else if (m_types.isSubtype(expParams[pi], candParams[pi])) {
                score += 10;
            } else {
                paramsMatch = false;
                break;
            }
        }
        if (!paramsMatch) {
            continue;
        }
        if (m_types.isValid(expRet) && m_types.isValid(candRet)) {
            if (expRet == m_types.unitType()) {
                if (candRet != m_types.unitType() && candRet != m_types.nothingType()) {
                    continue;
                }
            } else if (candRet != expRet && !m_types.isSubtype(candRet, expRet)) {
                continue;
            }
        }
        if (hasFnExp && f.isSuspend != m_types.get(unwrapFunExpected(expectedType)).isSuspend) {
            continue;
        }
        matches.push_back(MatchCand{ti, score, std::move(inferred)});
    }
    if (matches.empty()) {
        return nullptr;
    }
    int maxScore = matches[0].score;
    for (const auto& m : matches) {
        if (m.score > maxScore) {
            maxScore = m.score;
        }
    }
    std::vector<MatchCand> best;
    for (auto& m : matches) {
        if (m.score == maxScore) {
            best.push_back(std::move(m));
        }
    }
    if (best.size() > 1) {
        diagError(m_currentFile, expr.loc, "overload resolution ambiguity for function reference '::" + name + "'");
        return errOut();
    }
    const auto& chosen = best[0];
    const auto& tmpl = *cands[chosen.ti];
    if (isStdFfiNativeCallbackFunc(tmpl) && !chosen.inferred.empty()) {
        if (!checkNativeCallbackFuncType(chosen.inferred[0], "std.ffi." + tmpl.astDecl->name, expr.loc, m_currentFile)) {
            return errOut();
        }
    }
    bool usedSharing = false;
    TypeId logicalRet = INVALID_TYPE_ID;
    std::vector<TypeId> logicalParams;
    uint32_t fid = instantiateGenericFunc(tmpl, chosen.ti, chosen.inferred, expr.loc, usedSharing, logicalRet, logicalParams);
    if (fid == INVALID_LIR_ID) {
        return errOut();
    }
    if (!m_funcChecked[fid] && m_funcSigs[fid].astDecl != nullptr) {
        bool savedInGen = m_inGenericInstantiation;
        m_inGenericInstantiation = true;
        checkFunction(fid, *m_hirMod);
        m_inGenericInstantiation = savedInGen;
    }
    FuncSig sig = m_funcSigs[fid];
    checkPrivateDepLeak(sig.ownerModule, sig.name, expr.loc, m_currentFile);
    if (!sig.isBuiltin && !sig.isPrelude) {
        checkPublicInlineAccess(sig.visibility, sig.isPublishedApi, sig.name, expr.loc);
    }
    if (sig.isDep && sig.isInline) {
        prepareCallee(sig.id);
    }

    TypeId retT = m_types.isValid(logicalRet) ? logicalRet : sig.returnType;
    auto fn = makeNestedFunction(0u, expr.loc);
    uint32_t lamNum = m_nextLambdaId++;
    fn->name = "__fref_" + std::to_string(lamNum);
    fn->isFunctionReference = true;
    fn->isExprBody = true;
    fn->isClosureEntry = true;
    fn->isSuspend = sig.isSuspend;
    fn->returnType = retT;
    fn->localCount = static_cast<uint32_t>(1u + expParams.size());
    fn->params.push_back(HirParam{0u, expr.loc, "__env", m_types.anyRefType()});
    for (size_t pi = 0; pi < expParams.size(); ++pi) {
        std::string pn = (pi < sig.paramNames.size() && !sig.paramNames[pi].empty()) ? sig.paramNames[pi] : ("p" + std::to_string(pi));
        fn->params.push_back(HirParam{static_cast<uint32_t>(1u + pi), expr.loc, std::move(pn), expParams[pi]});
    }
    auto fRefBindings = buildCallArgBindings(expr, chosen.inferred, {});
    if (m_collectDemandBindings) {
        m_symCallArgBindings[&expr] = fRefBindings;
    }
    auto call = std::make_unique<HirExpr>();
    call->kind = HirExpr::Kind::Call;
    call->loc = expr.loc;
    call->symbolId = sig.id;
    call->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{chosen.inferred, logicalParams, std::move(fRefBindings)});
    call->type = sig.returnType;
    for (size_t pi = 0; pi < sig.paramTypes.size(); ++pi) {
        auto pRef = std::make_unique<HirExpr>();
        pRef->kind = HirExpr::Kind::ParamRef;
        pRef->loc = expr.loc;
        pRef->symbolId = static_cast<uint32_t>(1u + pi);
        pRef->type = expParams[pi];
        call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), coerceExprToType(std::move(pRef), sig.paramTypes[pi], expr.loc, nullptr)});
    }
    if (usedSharing && m_types.isValid(logicalRet) && logicalRet != sig.returnType) {
        fn->body = wrapUncheckedRefCastIfNeeded(std::move(call), logicalRet);
    } else {
        fn->body = std::move(call);
    }

    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ClosureCreate;
    out->loc = expr.loc;
    out->type = m_types.internFunction(expParams, retT, false, sig.isSuspend);
    out->closureFunc = std::move(fn);
    out->closureEnvType = INVALID_TYPE_ID;
    if (m_types.isValid(expectedType) && m_types.isNullable(expectedType) && out->type != expectedType && m_types.isSubtype(out->type, expectedType)) {
        out = coerceExprToType(std::move(out), expectedType, expr.loc, nullptr);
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
    if (isStdFfiNativeCallbackType(*tmpl)) {
        const FileScope* curFs = currentFileScope();
        if (curFs == nullptr || curFs->moduleName != "std") {
            diagError(m_currentFile, expr.loc, "type 'NativeCallback' has no accessible constructor");
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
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

    // 也可从 expectedType 推导（如 val h: Holder<String?> = Holder(null)）
    AstTypeName selfRet;
    selfRet.name = tmpl->name;
    for (const auto& tp : decl.typeParams) {
        AstTypeName argTn;
        argTn.name = tp.name;
        selfRet.typeArgs.push_back(std::move(argTn));
    }
    PrecheckedArgs preArgs;
    std::vector<TypeId> typeArgs;
    if (!explicitArgs.empty()) {
        typeArgs = explicitArgs;
    } else {
        preArgs = precheckInferenceArgs(argViews, true);
        if (!tryInferGenericArgs(decl.typeParams, nullptr, INVALID_TYPE_ID, decl.primaryParams, preArgs.types, &selfRet, expectedType, {}, typeArgs)) {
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
    if (meta.ownerModule == "std" && m_types.nameOf(m_types.canonicalOf(instTid)).rfind("std.ffi.NativeCallback<", 0) == 0) {
        const FileScope* curFs = currentFileScope();
        if (curFs == nullptr || curFs->moduleName != "std") {
            diagError(m_currentFile, expr.loc, "type 'NativeCallback' has no accessible constructor");
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
    }
    checkPublicInlineAccess(meta.visibility, meta.isPublishedApi, m_types.nameOf(instTid), expr.loc);
    uint32_t ctorId = meta.primaryCtorFuncId;
    if (ctorId == INVALID_LIR_ID && !meta.secondaryCtorFuncIds.empty()) {
        if (meta.secondaryCtorFuncIds.size() == 1u) {
            ctorId = meta.secondaryCtorFuncIds[0];
        } else {
            std::vector<uint32_t> evalMap;
            if (matchOverload(meta.secondaryCtorFuncIds, argViews, nullptr, ctorId, evalMap, expr.loc, typeName) != 0) {
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
        }
    }
    if (ctorId == INVALID_LIR_ID) {
        diagError(m_currentFile, expr.loc, "type '" + m_types.nameOf(instTid) + "' has no primary constructor");
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    auto ctorSig = m_funcSigs[ctorId];
    checkMemberOrCtorVisibility(meta, ctorSig, "constructor of '" + m_types.nameOf(instTid) + "'", expr.loc);
    ctorSig.typeParamBindings = meta.typeParamBindings;
    std::vector<TypeId> logicalParams = ctorSig.paramTypes;
    if (auto lpit = meta.logicalMethodParamTypes.find(ctorId); lpit != meta.logicalMethodParamTypes.end()) {
        logicalParams = lpit->second;
    }
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Call;
    out->loc = expr.loc;
    out->symbolId = ctorId;
    out->type = instTid;
    if (logicalParams != ctorSig.paramTypes)
        out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{{}, logicalParams});
    if (hasClassContext(m_types, instTid)) {
        // 构造器本身无函数形参，实参来自所有者视图
        auto bindings = buildCallArgBindings(expr, typeArgs, expr.callTypeArgs);
        if (m_collectDemandBindings)
            m_symCallArgBindings[&expr] = bindings;
        out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{{}, logicalParams, std::move(bindings)});
    }
    SymCallSite site;
    site.decl = &decl;
    site.typeParams = &decl.typeParams;
    if (ctorId == meta.primaryCtorFuncId) {
        site.params = &decl.primaryParams;
    }
    site.returnAst = &selfRet;
    site.declFile = tmpl->sourceFile;
    site.explicitTypeArgs = &expr.callTypeArgs;
    site.inferredTypeArgs = typeArgs;
    site.expectedType = expectedType;
    site.paramSyms = ctorSig.paramSymTypes;
    prepareCallSite(site, argViews, preArgs);
    out->callArgs = checkAndOrderCallArgs(argViews, logicalParams, ctorSig.paramNames, ctorSig.paramDefaults, 0u, nullptr, &ctorSig, callArgSymsOf(site));
    out->symType = resolveCtorSymType(site, out->callArgs, tmpl->ownerNamespace.empty() ? tmpl->name : (tmpl->ownerNamespace + "." + tmpl->name));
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

    // 也可从 expectedType 推导（如 val h: Holder<String?> = Holder(null)）
    AstTypeName selfRet;
    selfRet.name = tmpl->name;
    for (const auto& tp : decl.typeParams) {
        AstTypeName argTn;
        argTn.name = tp.name;
        selfRet.typeArgs.push_back(std::move(argTn));
    }
    PrecheckedArgs preArgs;
    std::vector<TypeId> typeArgs;
    if (!explicitArgs.empty()) {
        typeArgs = explicitArgs;
    } else {
        preArgs = precheckInferenceArgs(argViews, true);
        if (!tryInferGenericArgs(decl.typeParams, nullptr, INVALID_TYPE_ID, targetVar->params, preArgs.types, &selfRet, expectedType, {}, typeArgs)) {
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
    SymCallSite site;
    site.decl = &decl;
    site.typeParams = &decl.typeParams;
    site.params = &targetVar->params;
    site.returnAst = &selfRet;
    site.declFile = tmpl->sourceFile;
    site.explicitTypeArgs = &expr.callTypeArgs;
    site.inferredTypeArgs = typeArgs;
    site.expectedType = expectedType;
    if (vm.ordinal < meta.enumVariantFieldSymTypes.size()) {
        site.paramSyms = meta.enumVariantFieldSymTypes[vm.ordinal];
    }
    prepareCallSite(site, argViews, preArgs);
    auto ordered = checkAndOrderCallArgs(argViews, logicalFieldTypes, vm.fieldNames, defs, 0u, nullptr, nullptr, callArgSymsOf(site));
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::EnumConstruct;
    out->loc = expr.loc;
    out->type = instTid;
    out->enumVariantIndex = vm.ordinal;
    // 负载实参随后移入变体节点，须先取其符号类型
    out->symType = resolveCtorSymType(site, ordered, tmpl->ownerNamespace.empty() ? tmpl->name : (tmpl->ownerNamespace + "." + tmpl->name));
    out->enumPayloadArgs.resize(vm.fieldTypes.size());
    for (auto& a : ordered) {
        if (a.paramIndex < out->enumPayloadArgs.size()) {
            out->enumPayloadArgs[a.paramIndex] = coerceExprToType(std::move(a.value), vm.fieldTypes[a.paramIndex], expr.loc, nullptr);
        }
    }
    return out;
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
    m_types.setGenericMetadata(clsId, "Boxed", dispName, {valueType}, {false}, "Boxed", {false});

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
    pm.symType = m_symTypes.internTypeParam(symDeclOf(&m_autoBoxedClasses), true, 0u);
    meta.fieldSymTypes.push_back(pm.symType);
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
    allocStmt->isCtorSelf = true;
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

bool TypeChecker::isContextAllocator(uint32_t fid) const {
    if (fid >= m_funcSigs.size())
        return false;
    const auto& sig = m_funcSigs[fid];
    return (sig.isCtor && hasClassContext(m_types, sig.ownerStructType)) || (sig.ownerModule == "std" && sig.name == "_allocRefArray");
}

SymTypeId TypeChecker::contextArgumentSym(const HirExpr& node, uint32_t index) const {
    if (isContextAllocator(node.symbolId))
        return node.genericCall && node.genericCall->arrayType != INVALID_TYPE_ID ? node.castTargetSym : node.symType;
    if (node.bodySubst && node.symbolId < m_funcSigs.size()) {
        if (const auto* args = node.bodySubst->find(symDeclOf(m_funcSigs[node.symbolId].astDecl)); args && index < args->size())
            return args->at(index);
    }
    return INVALID_SYM_TYPE_ID;
}

std::unordered_map<TypeId, uint64_t> TypeChecker::equalityParamMasks(const HirModule& mod, const std::vector<TypeId>& owners) const {
    std::unordered_map<TypeId, uint64_t> masks;
    if (owners.empty())
        return masks;
    // 相等性兼容键仍负责绑定差异。共享体从上下文读取的实参以及写入别的实例的字段类型，还需要在调用前按位置相等
    // 从用户定义的 equals/hashCode 出发，不把无关成员、自动内容比较或只读访问计入。递归与互调在有限位集上收敛
    struct EqualityUse {
        uint64_t owner = 0;
        uint64_t function = 0;
    };
    std::vector<EqualityUse> equality(mod.functions.size());
    std::vector<uint32_t> reachable;
    std::vector<bool> visited(mod.functions.size());
    auto follow = [&](uint32_t id) {
        if (id < mod.functions.size() && mod.functions[id].body && !visited[id]) {
            visited[id] = true;
            reachable.push_back(id);
        }
    };
    for (auto id : owners) {
        const auto& meta = m_structs.at(id);
        for (auto root : {meta.equalsFuncId, meta.hashCodeFuncId})
            if (root < m_funcSigs.size() && m_funcSigs[root].astDecl)
                follow(root);
    }
    const auto position = [](size_t i) { return i < 64u ? uint64_t{1} << i : UINT64_MAX; };
    bool changed;
    do {
        changed = false;
        for (size_t i = 0; i < reachable.size(); ++i) {
            const uint32_t fid = reachable[i];
            const auto before = equality[fid];
            auto& use = equality[fid];
            auto mark = [&](auto& self, SymTypeId sym) -> void {
                if (!m_symTypes.isValid(sym))
                    return;
                const auto& n = m_symTypes.get(sym);
                if (n.kind == SymTypeKind::TypeParam)
                    (n.isOwnerParam ? use.owner : use.function) |= position(n.paramIndex);
                self(self, n.elem);
                for (auto arg : n.args)
                    self(self, arg);
                self(self, n.ret);
            };
            auto member = [&](uint32_t callee, const HirExpr* recv) {
                if (callee >= equality.size())
                    return;
                follow(callee);
                uint64_t mask = equality[callee].owner;
                if (!mask)
                    return;
                const auto& receiver = m_symTypes.get(recv ? recv->symType : INVALID_SYM_TYPE_ID);
                if (receiver.kind == SymTypeKind::Generic) {
                    for (size_t k = 0; k < receiver.args.size(); ++k)
                        if (mask & position(k))
                            mark(mark, receiver.args[k]);
                } else if (receiver.kind == SymTypeKind::BuiltinArray) {
                    mark(mark, receiver.elem);
                } else if (mod.functions[callee].ownerStructType == mod.functions[fid].ownerStructType) {
                    use.owner |= mask;
                } else if (recv) {
                    mark(mark, recv->symType);
                }
            };
            walkHir(*mod.functions[fid].body, [&](const auto& node) {
                using N = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<N, HirExpr>) {
                    using K = HirExpr::Kind;
                    if (node.kind == K::TypeCheck || node.kind == K::TypeCast || node.kind == K::RawArrayAlloc)
                        mark(mark, node.castTargetSym);
                    if (node.kind == K::DataCopyCall || node.kind == K::StructConstruct)
                        mark(mark, node.symType);
                    if (node.kind == K::When)
                        for (const auto& entry : node.whenEntries)
                            for (const auto& cond : entry.conditions)
                                mark(mark, cond.targetSym);
                    // 动态调用可能把实参写入外部槽位。签名和实参涉及的位置都需要兼容
                    if (node.kind == K::ClosureCall || node.kind == K::VirtualCall || node.isVirtualProp) {
                        mark(mark, node.symType);
                        for (const auto& arg : node.callArgs)
                            if (arg.value)
                                mark(mark, arg.value->symType);
                        if (node.object)
                            mark(mark, node.object->symType);
                    } else if ((node.kind == K::Call || node.kind == K::MethodCall || node.kind == K::PropGetCall) && node.symbolId < equality.size()) {
                        if (isContextAllocator(node.symbolId)) {
                            mark(mark, contextArgumentSym(node, 0));
                        } else {
                            // 静态绑定的闭合声明没有形参可替换，重载差异已由兼容键覆盖。无体时保守计入开放的所有者和方法实参
                            const auto& callee = mod.functions[node.symbolId];
                            if (!callee.body && node.object && m_types.isValid(callee.ownerStructType) && !m_types.get(callee.ownerStructType).genericDisplayArgs.empty())
                                mark(mark, node.object->symType);
                            member(node.symbolId, node.object.get());
                            if (node.genericCall && node.symbolId < m_funcSigs.size()) {
                                const auto it = m_declParamNeedsWitness.find(m_funcSigs[node.symbolId].astDecl);
                                for (size_t k = 0; k < node.genericCall->arguments.size(); ++k) {
                                    const bool forwarded = it != m_declParamNeedsWitness.end() && k < it->second.size() && it->second[k];
                                    if (forwarded || !callee.body || (equality[node.symbolId].function & position(k)))
                                        mark(mark, contextArgumentSym(node, static_cast<uint32_t>(k)));
                                }
                            }
                        }
                    }
                } else if constexpr (std::is_same_v<N, HirLValue>) {
                    if (!node.steps.empty() || node.rootKind == HirLValue::RootKind::Global)
                        mark(mark, node.symType);
                    for (const auto& step : node.steps) {
                        member(step.getterFuncId, node.rootExpr.get());
                        member(step.setterFuncId, node.rootExpr.get());
                    }
                } else if constexpr (std::is_same_v<N, HirStmt>) {
                    for (auto id : {node.operatorFuncId, node.forListSizeGetterFn, node.forListGetFn, node.forIteratorFn, node.forHasNextFn, node.forNextFn})
                        member(id, nullptr);
                }
                return true;
            });
            changed |= use.owner != before.owner || use.function != before.function;
        }
    } while (changed);
    for (auto id : owners) {
        const auto& meta = m_structs.at(id);
        uint64_t mask = 0;
        for (auto root : {meta.equalsFuncId, meta.hashCodeFuncId})
            if (root < m_funcSigs.size() && root < equality.size() && m_funcSigs[root].astDecl)
                mask |= equality[root].owner;
        masks[id] = mask;
    }

    return masks;
}

void TypeChecker::materializeTypeWitnesses(HirModule& mod) {
    std::vector<TypeId> owners;
    for (const auto& [id, meta] : m_structs) {
        if (!hasClassContext(mod.types, id) || mod.types.canonicalOf(id) != id)
            continue;
        if (!meta.isDep)
            owners.push_back(id);
        else if (auto it = m_plan.sharedEqualityMasks.find(meta.astDecl); it != m_plan.sharedEqualityMasks.end())
            mod.types.setEqualityParamMask(id, it->second);
    }
    for (auto [id, mask] : equalityParamMasks(mod, owners))
        mod.types.setEqualityParamMask(id, mask);
    for (const auto& view : mod.types.allTypes()) {
        const auto canonical = mod.types.canonicalOf(view.id);
        if (canonical != view.id && mod.types.isValid(canonical))
            mod.types.setEqualityParamMask(view.id, mod.types.get(canonical).equalityParamMask);
    }

    const TypeId witnessType = mod.types.typeWitnessType();

    // 同一条结构遍历用于投影、动态构造和判定。位置来自声明符号，不能用 AnyRef 出现的顺序猜测
    constexpr uint32_t ownerKey = 0x80000000u;
    constexpr uint32_t selfKey = UINT32_MAX;
    constexpr uint32_t arrayKey = UINT32_MAX - 1u;
    auto contextText = [&](TypeId type, SymTypeId sym, const std::function<std::string(uint32_t)>& param) {
        auto encode = [&](auto& self, TypeId t, SymTypeId s) -> std::string {
            const auto& node = m_symTypes.get(s);
            // 对 T? 做 !! 或智能转换后，T 本身仍可能绑定可空实参
            if (node.kind == SymTypeKind::NullChecked && mod.types.isNullable(t))
                return self(self, t, node.elem);
            const bool nonNull = node.kind == SymTypeKind::NonNull || node.kind == SymTypeKind::NullChecked;
            const auto& core = nonNull ? m_symTypes.get(m_symTypes.unwrapNullable(node.elem)) : node;
            if (core.kind == SymTypeKind::TypeParam) {
                std::string placeholder = param((core.isOwnerParam ? ownerKey : 0u) | core.paramIndex);
                if (!placeholder.empty())
                    return nonNull ? placeholder + "!" : placeholder;
            }
            if (node.kind == SymTypeKind::Nullable && !mod.types.isNullable(t))
                return self(self, t, node.elem) + "?";
            size_t index = 0;
            return mod.types.contextSigOf(t, [&](TypeId child) {
                SymTypeId arg = node.elem;
                if (node.kind == SymTypeKind::Generic || node.kind == SymTypeKind::Function) {
                    arg = index < node.args.size() ? node.args[index] : node.ret;
                    ++index;
                }
                return self(self, child, arg);
            });
        };
        return encode(encode, type, sym);
    };

    // 与接口表使用相同声明顺序，继承和重排由已绑定的符号实参决定
    for (const auto& info : mod.types.allTypes()) {
        if (mod.types.canonicalOf(info.id) != info.id)
            continue;
        if (info.kind == TypeKind::RawArray) {
            mod.types.setProjectionSig(info.id, "RawArray/1;");
            continue;
        }
        if (info.kind != TypeKind::Class)
            continue;
        bool projectInterfaces = std::ranges::any_of(info.implementedInterfaces, [&](TypeId t) { return hasGenericIdentity(mod.types, t); });
        if (!projectInterfaces && info.genericDisplayArgs.empty())
            continue;
        const auto meta = m_structs.find(info.id);
        std::string projections;
        if (info.genericDisplayArgs.empty()) {
            projections = "!" + mod.types.contextSigOf(info.id) + ";";
        } else {
            auto signature = mod.types.contextSigOf(info.id);
            projections = signature.substr(0, signature.find('<')) + "/" + std::to_string(info.genericDisplayArgs.size()) + ";";
        }
        for (size_t i = 0; projectInterfaces && i < info.implementedInterfaces.size(); ++i) {
            if (i != 0)
                projections += ';';
            SymTypeId sym = meta != m_structs.end() && i < meta->second.superIfaceSymTypes.size() ? meta->second.superIfaceSymTypes[i] : INVALID_SYM_TYPE_ID;
            projections += contextText(info.implementedInterfaces[i], sym, [&](uint32_t key) { return (key & ownerKey) && (key & ~ownerKey) < info.genericDisplayArgs.size() ? "@" + std::to_string(key & ~ownerKey) : std::string{}; });
        }
        mod.types.setProjectionSig(info.id, projections);
    }

    std::vector<bool> allocators(mod.functions.size());
    std::vector<std::vector<HirWitnessSlot>> perFnWitnessSlots(mod.functions.size());
    for (size_t fid = 0; fid < mod.functions.size() && fid < m_funcSigs.size(); ++fid) {
        auto& fn = mod.functions[fid];
        const auto& sig = m_funcSigs[fid];
        if (isContextAllocator(static_cast<uint32_t>(fid))) {
            allocators[fid] = true;
            uint32_t slot = static_cast<uint32_t>(fn.params.size());
            shiftFunctionLocalSlots(fn, slot);
            fn.params.push_back(HirParam{slot, fn.loc, "$owner_0", witnessType});
            fn.witnessSlots.push_back(HirWitnessSlot{slot, 0u, 0u});
            perFnWitnessSlots[fid] = fn.witnessSlots;
            continue;
        }
        if (sig.isBuiltin || sig.isPrelude || sig.astDecl == nullptr || sig.astDecl->typeParams.empty()) {
            continue;
        }
        auto witIt = m_declParamNeedsWitness.find(sig.astDecl);
        if (witIt == m_declParamNeedsWitness.end()) {
            continue;
        }
        const auto& witVec = witIt->second;
        for (size_t k = 0; k < sig.astDecl->typeParams.size(); ++k) {
            bool declNeeds = (k < witVec.size() && witVec[k]);
            bool forcedRt = (k < fn.runtimeTypeRequired.size() && fn.runtimeTypeRequired[k]);
            bool isRefCanon = (k < fn.canonicalArguments.size() && mod.types.isReference(fn.canonicalArguments[k]));
            if (!declNeeds || forcedRt || !isRefCanon) {
                continue;
            }
            uint32_t slot = static_cast<uint32_t>(fn.params.size());
            shiftFunctionLocalSlots(fn, slot);
            fn.params.push_back(HirParam{slot, fn.loc, "$witness_" + std::to_string(k), witnessType});
            HirWitnessSlot ws{slot, static_cast<uint32_t>(k), 0u};
            perFnWitnessSlots[fid].push_back(ws);
            if (!fn.isInline) {
                fn.witnessSlots.push_back(ws);
            }
        }
    }

    struct WitnessAccess {
        enum class Kind : uint8_t {
            Param,
            Local,
            EnvField,
            Receiver,
            ArrayField,
            Owner
        };
        Kind kind = Kind::Param;
        uint32_t slotOrField = 0;
        TypeId envType = INVALID_TYPE_ID;
        uint32_t argIndex = 0;
    };
    using WitnessEnv = std::map<uint32_t, WitnessAccess>;

    auto makeWitnessRead = [&](const WitnessAccess& acc, SourceLoc loc) -> std::unique_ptr<HirExpr> {
        if (acc.kind == WitnessAccess::Kind::Receiver || acc.kind == WitnessAccess::Kind::ArrayField || acc.kind == WitnessAccess::Kind::Owner) {
            auto source = std::make_unique<HirExpr>();
            source->kind = HirExpr::Kind::ParamRef;
            source->type = acc.kind == WitnessAccess::Kind::Owner ? witnessType : acc.envType;
            source->loc = loc;
            source->symbolId = acc.slotOrField;
            auto projection = std::make_unique<HirExpr>();
            projection->kind = HirExpr::Kind::TypeWitnessConst;
            projection->type = witnessType;
            projection->loc = loc;
            projection->fieldIndex = acc.argIndex;
            if (acc.kind == WitnessAccess::Kind::ArrayField) {
                auto field = std::make_unique<HirExpr>();
                field->kind = HirExpr::Kind::FieldAccess;
                field->type = mod.types.get(acc.envType).fields.front().type;
                field->loc = loc;
                field->object = std::move(source);
                source = std::move(field);
            }
            projection->castTargetType = acc.kind == WitnessAccess::Kind::Owner ? acc.envType : source->type;
            projection->operand = std::move(source);
            return projection;
        }
        if (acc.kind == WitnessAccess::Kind::Param || acc.kind == WitnessAccess::Kind::Local) {
            auto ref = std::make_unique<HirExpr>();
            ref->kind = (acc.kind == WitnessAccess::Kind::Param) ? HirExpr::Kind::ParamRef : HirExpr::Kind::LocalRef;
            ref->loc = loc;
            ref->symbolId = acc.slotOrField;
            ref->type = witnessType;
            return ref;
        }
        auto envRef = std::make_unique<HirExpr>();
        envRef->kind = HirExpr::Kind::ParamRef;
        envRef->loc = loc;
        envRef->symbolId = 0u;
        envRef->type = acc.envType;
        auto fld = std::make_unique<HirExpr>();
        fld->kind = HirExpr::Kind::ClassFieldAccess;
        fld->loc = loc;
        fld->type = witnessType;
        fld->object = std::move(envRef);
        fld->fieldIndex = acc.slotOrField;
        return fld;
    };

    auto makeContext = [&](TypeId type, SymTypeId sym, const WitnessEnv& env, SourceLoc loc, const std::vector<HirGenericArgBinding>* bindings = nullptr) -> std::unique_ptr<HirExpr> {
        auto expr = std::make_unique<HirExpr>();
        expr->kind = HirExpr::Kind::TypeWitnessConst;
        expr->type = witnessType;
        expr->loc = loc;
        expr->castTargetType = type;
        std::map<uint32_t, size_t> slots;
        auto param = [&](uint32_t key) -> std::string {
            auto source = env.find(key);
            if (source == env.end())
                return {};
            auto [it, inserted] = slots.try_emplace(key, slots.size());
            if (inserted)
                expr->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(it->second), makeWitnessRead(source->second, loc)});
            return "@" + std::to_string(it->second);
        };
        if (m_symTypes.dependsOnTypeParam(sym))
            expr->stringValue = contextText(type, sym, param);
        if (slots.empty() && bindings && !bindings->empty()) {
            size_t index = 0;
            expr->stringValue = mod.types.contextSigOf(type, [&](TypeId arg) {
                if (index < bindings->size()) {
                    const auto& ab = (*bindings)[index++];
                    if (ab.callerTypeParamIndex >= 0) {
                        std::string result = param(static_cast<uint32_t>(ab.callerTypeParamIndex));
                        if (!result.empty())
                            return result + (ab.derivedNullable ? "?" : "");
                    }
                }
                return mod.types.contextSigOf(arg);
            });
        }
        if (slots.empty())
            expr->stringValue.clear();
        else if (expr->stringValue == "@0")
            return std::move(expr->callArgs.front().value);
        else if (expr->stringValue == "@0?") {
            expr->kind = HirExpr::Kind::TypeWitnessDeriveNullable;
            expr->operand = std::move(expr->callArgs.front().value);
            expr->callArgs.clear();
        }
        return expr;
    };

    struct LocalFuncWitInfo {
        std::vector<uint32_t> witnessKeys;
        uint32_t declBarrierDepth = 0;
    };
    std::unordered_map<uint32_t, LocalFuncWitInfo> localFuncWitnesses;

    auto collectNeededWitnessKeys = [&](const HirExpr& root, const WitnessEnv& outerEnv, bool* outHasDirectLocalFunc) {
        std::vector<uint32_t> needed;
        auto mark = [&](uint32_t k) {
            if (outerEnv.contains(k) && std::find(needed.begin(), needed.end(), k) == needed.end()) {
                needed.push_back(k);
            }
        };
        auto markSym = [&](auto& self, SymTypeId sym) -> void {
            if (!m_symTypes.isValid(sym))
                return;
            const auto& n = m_symTypes.get(sym);
            if (n.kind == SymTypeKind::TypeParam)
                mark((n.isOwnerParam ? ownerKey : 0u) | n.paramIndex);
            self(self, n.elem);
            for (auto a : n.args)
                self(self, a);
            self(self, n.ret);
        };
        if (outerEnv.empty()) {
            return needed;
        }
        walkHir(root, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, HirExpr>) {
                if (node.kind == HirExpr::Kind::RawArrayAlloc) {
                    markSym(markSym, node.castTargetSym);
                } else if (node.kind == HirExpr::Kind::DataCopyCall) {
                    markSym(markSym, node.symType);
                } else if (node.kind == HirExpr::Kind::TypeCheck || node.kind == HirExpr::Kind::TypeCast) {
                    markSym(markSym, node.castTargetSym);
                    if (node.witnessTypeParamIndex >= 0) {
                        mark(static_cast<uint32_t>(node.witnessTypeParamIndex));
                    }
                } else if (node.kind == HirExpr::Kind::When) {
                    for (const auto& we : node.whenEntries) {
                        for (const auto& wc : we.conditions) {
                            markSym(markSym, wc.targetSym);
                            if ((wc.kind == HirWhenCondition::Kind::IsType || wc.kind == HirWhenCondition::Kind::NotIsType) && wc.witnessTypeParamIndex >= 0) {
                                mark(static_cast<uint32_t>(wc.witnessTypeParamIndex));
                            }
                        }
                    }
                } else if ((node.kind == HirExpr::Kind::Call || node.kind == HirExpr::Kind::MethodCall) && node.symbolId < perFnWitnessSlots.size() && !perFnWitnessSlots[node.symbolId].empty() && node.genericCall) {
                    for (const auto& ws : perFnWitnessSlots[node.symbolId]) {
                        markSym(markSym, contextArgumentSym(node, ws.logicalTypeParamIndex));
                        for (size_t i = 0; i < node.genericCall->argBindings.size(); ++i) {
                            if (!allocators[node.symbolId] && ws.logicalTypeParamIndex != i)
                                continue;
                            auto mask = node.genericCall->argBindings[i].mentionedCallerParamMask;
                            for (uint32_t k = 0; k < 64u; ++k)
                                if (mask & (1ULL << k))
                                    mark(k);
                        }
                    }
                } else if (node.kind == HirExpr::Kind::LocalFuncCall) {
                    if (auto lfit = localFuncWitnesses.find(node.symbolId); lfit != localFuncWitnesses.end()) {
                        for (uint32_t wk : lfit->second.witnessKeys) {
                            mark(wk);
                        }
                    }
                }
            } else if constexpr (std::is_same_v<N, HirStmt>) {
                if (node.kind == HirStmt::Kind::LocalFunc && outHasDirectLocalFunc != nullptr) {
                    *outHasDirectLocalFunc = true;
                }
            }
            return true;
        });
        std::sort(needed.begin(), needed.end());
        return needed;
    };

    // 局部函数只能捕获父级槽。接收者投影和闭包字段先存入临时槽，避免把 this 当成类型指针
    auto prepareLocalCaptures = [&](HirFunction& fn, WitnessEnv& env) {
        bool hasLocals = false;
        const auto keys = collectNeededWitnessKeys(*fn.body, env, &hasLocals);
        if (!hasLocals)
            return;
        auto block = std::make_unique<HirExpr>();
        block->kind = HirExpr::Kind::Block;
        block->loc = fn.body->loc;
        block->type = fn.body->type;
        for (uint32_t key : keys) {
            auto& access = env.at(key);
            if (access.kind == WitnessAccess::Kind::Param || access.kind == WitnessAccess::Kind::Local)
                continue;
            auto decl = std::make_unique<HirStmt>();
            decl->kind = HirStmt::Kind::VarDecl;
            decl->loc = fn.loc;
            decl->varId = fn.localCount++;
            decl->isVal = true;
            decl->varType = witnessType;
            decl->varName = "$context_local_" + std::to_string(key);
            decl->value = makeWitnessRead(access, fn.loc);
            access = WitnessAccess{WitnessAccess::Kind::Local, decl->varId, INVALID_TYPE_ID};
            block->stmts.push_back(std::move(decl));
        }
        if (!block->stmts.empty()) {
            block->tailExpr = std::move(fn.body);
            fn.body = std::move(block);
        }
    };

    auto rewriteNode = [&](auto& self, auto& node, const WitnessEnv& curEnv, uint32_t closureDepth) -> void {
        using NodeT = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<NodeT, HirExpr>) {
            if (node.kind == HirExpr::Kind::ClosureCreate && node.closureFunc) {
                for (auto& cap : node.closureCaptureExprs) {
                    if (cap) {
                        self(self, *cap, curEnv, closureDepth);
                    }
                }
                auto& cfn = *node.closureFunc;
                if (!cfn.body) {
                    return;
                }
                bool hasLocalFuncInside = false;
                auto needed = collectNeededWitnessKeys(*cfn.body, curEnv, &hasLocalFuncInside);
                WitnessEnv innerEnv;
                if (!needed.empty()) {
                    TypeId oldEnv = node.closureEnvType;
                    std::string envName = "__witness_env_" + std::to_string(mod.types.allTypes().size());
                    std::vector<StructFieldInfo> fields;
                    if (mod.types.isValid(oldEnv)) {
                        fields = mod.types.get(oldEnv).fields;
                    }
                    for (uint32_t wk : needed) {
                        uint32_t fidx = static_cast<uint32_t>(fields.size());
                        fields.push_back(StructFieldInfo{"$witness_" + std::to_string(wk), witnessType, 0u, 0u, true, false});
                        node.closureCaptureExprs.push_back(makeWitnessRead(curEnv.at(wk), node.loc));
                        innerEnv[wk] = WitnessAccess{WitnessAccess::Kind::EnvField, fidx, INVALID_TYPE_ID};
                    }
                    TypeId newEnv = mod.types.reserveClosureEnv(envName, envName);
                    mod.types.finalizeClassLayout(newEnv, std::move(fields));
                    mod.types.refreshCompositeLayouts();
                    cfn.params.at(0).type = newEnv;
                    node.closureEnvType = newEnv;
                    for (auto& [wk, acc] : innerEnv) {
                        (void)wk;
                        acc.envType = newEnv;
                    }
                    transformHir(
                        *cfn.body, [](auto&) {},
                        [&]<class SubN>(SubN& sub) {
                            if constexpr (std::is_same_v<SubN, HirExpr>) {
                                if (sub.kind == HirExpr::Kind::ParamRef && sub.symbolId == 0u) {
                                    sub.type = newEnv;
                                }
                            }
                            return !std::is_same_v<SubN, HirFunction>;
                        });
                    if (hasLocalFuncInside)
                        prepareLocalCaptures(cfn, innerEnv);
                }
                self(self, *cfn.body, innerEnv, closureDepth + 1u);
                return;
            }
        } else if constexpr (std::is_same_v<NodeT, HirStmt>) {
            if (node.kind == HirStmt::Kind::LocalFunc && node.localFunc) {
                auto& lfn = *node.localFunc;
                WitnessEnv innerEnv;
                if (lfn.body && !curEnv.empty()) {
                    auto needed = collectNeededWitnessKeys(*lfn.body, curEnv, nullptr);
                    if (!needed.empty()) {
                        LocalFuncWitInfo info;
                        info.witnessKeys = needed;
                        info.declBarrierDepth = closureDepth;
                        for (uint32_t wk : needed) {
                            const auto& outerAcc = curEnv.at(wk);
                            uint32_t innerSlot = static_cast<uint32_t>(lfn.params.size());
                            shiftFunctionLocalSlots(lfn, innerSlot);
                            lfn.params.push_back(HirParam{innerSlot, lfn.loc, "$witness_" + std::to_string(wk), witnessType});
                            bool outerIsParam = (outerAcc.kind == WitnessAccess::Kind::Param);
                            lfn.captures.push_back(HirCapture{outerAcc.slotOrField, outerIsParam, witnessType, innerSlot});
                            innerEnv[wk] = WitnessAccess{WitnessAccess::Kind::Param, innerSlot, INVALID_TYPE_ID};
                        }
                        localFuncWitnesses[lfn.id] = std::move(info);
                    }
                }
                if (lfn.body) {
                    self(self, *lfn.body, innerEnv, closureDepth);
                }
                return;
            }
        }

        hirChildren(node, [&](auto& child) {
            using ChildT = std::decay_t<decltype(child)>;
            if constexpr (std::is_same_v<ChildT, std::unique_ptr<HirFunction>> || std::is_same_v<ChildT, HirFunction>) {
                return;
            } else if constexpr (requires { child.get(); }) {
                if (child) {
                    self(self, *child, curEnv, closureDepth);
                }
            } else {
                self(self, child, curEnv, closureDepth);
            }
        });

        if constexpr (std::is_same_v<NodeT, HirExpr>) {
            if (node.kind == HirExpr::Kind::ClassAlloc && hasClassContext(mod.types, node.type)) {
                node.operand = curEnv.contains(selfKey) ? makeWitnessRead(curEnv.at(selfKey), node.loc) : makeContext(node.type, node.symType, curEnv, node.loc);
            } else if (node.kind == HirExpr::Kind::RawArrayAlloc) {
                node.rhs = curEnv.contains(arrayKey) ? makeWitnessRead(curEnv.at(arrayKey), node.loc) : makeContext(node.type, node.castTargetSym, curEnv, node.loc);
            }
            if (node.kind == HirExpr::Kind::TypeCheck || node.kind == HirExpr::Kind::TypeCast) {
                if (node.witnessTypeParamIndex >= 0 && curEnv.contains(static_cast<uint32_t>(node.witnessTypeParamIndex))) {
                    node.rhs = makeWitnessRead(curEnv.at(static_cast<uint32_t>(node.witnessTypeParamIndex)), node.loc);
                }
                if (!node.rhs && node.checkEnumVariantOrdinal < 0 && mod.types.isReference(node.castTargetType) && (hasGenericIdentity(mod.types, node.castTargetType) || m_symTypes.dependsOnTypeParam(node.castTargetSym)))
                    node.rhs = makeContext(node.castTargetType, node.castTargetSym, curEnv, node.loc);
            } else if (node.kind == HirExpr::Kind::When) {
                for (auto& we : node.whenEntries) {
                    for (auto& wc : we.conditions) {
                        if ((wc.kind == HirWhenCondition::Kind::IsType || wc.kind == HirWhenCondition::Kind::NotIsType) && wc.witnessTypeParamIndex >= 0 && curEnv.contains(static_cast<uint32_t>(wc.witnessTypeParamIndex))) {
                            wc.expr = makeWitnessRead(curEnv.at(static_cast<uint32_t>(wc.witnessTypeParamIndex)), wc.loc);
                        }
                        if (!wc.expr && wc.enumVariantOrdinal < 0 && (wc.kind == HirWhenCondition::Kind::IsType || wc.kind == HirWhenCondition::Kind::NotIsType) && mod.types.isReference(wc.targetType) &&
                            (hasGenericIdentity(mod.types, wc.targetType) || m_symTypes.dependsOnTypeParam(wc.targetSym)))
                            wc.expr = makeContext(wc.targetType, wc.targetSym, curEnv, node.loc);
                    }
                }
            } else if (node.kind == HirExpr::Kind::LocalFuncCall) {
                if (auto lfit = localFuncWitnesses.find(node.symbolId); lfit != localFuncWitnesses.end()) {
                    bool crossedClosure = (closureDepth > lfit->second.declBarrierDepth);
                    if (crossedClosure || !node.closureCaptureExprs.empty()) {
                        for (uint32_t wk : lfit->second.witnessKeys) {
                            if (curEnv.contains(wk)) {
                                node.closureCaptureExprs.push_back(makeWitnessRead(curEnv.at(wk), node.loc));
                            }
                        }
                    }
                }
            } else if ((node.kind == HirExpr::Kind::Call || node.kind == HirExpr::Kind::MethodCall || node.kind == HirExpr::Kind::DataCopyCall) && node.symbolId < perFnWitnessSlots.size() && !perFnWitnessSlots[node.symbolId].empty()) {
                const auto& slots = perFnWitnessSlots[node.symbolId];
                const auto& callee = mod.functions[node.symbolId];
                for (const auto& ws : slots) {
                    uint32_t r = ws.logicalTypeParamIndex;
                    std::unique_ptr<HirExpr> witArg;
                    if (allocators[node.symbolId]) {
                        const TypeId target = node.genericCall && node.genericCall->arrayType != INVALID_TYPE_ID ? node.genericCall->arrayType : node.type;
                        if (node.kind == HirExpr::Kind::Call && curEnv.contains(selfKey) && callee.isCtor && !node.genericCall && mod.types.canonicalOf(callee.ownerStructType) == mod.types.canonicalOf(curEnv.at(selfKey).envType))
                            witArg = makeWitnessRead(curEnv.at(selfKey), node.loc);
                        else
                            witArg = makeContext(target, contextArgumentSym(node, r), curEnv, node.loc, node.genericCall ? &node.genericCall->argBindings : nullptr);
                    } else if (node.genericCall && r < node.genericCall->argBindings.size() && !m_symTypes.dependsOnTypeParam(contextArgumentSym(node, r))) {
                        const auto& ab = node.genericCall->argBindings[r];
                        if (ab.callerTypeParamIndex >= 0 && curEnv.contains(static_cast<uint32_t>(ab.callerTypeParamIndex))) {
                            witArg = makeWitnessRead(curEnv.at(static_cast<uint32_t>(ab.callerTypeParamIndex)), node.loc);
                            if (ab.derivedNullable) {
                                auto drv = std::make_unique<HirExpr>();
                                drv->kind = HirExpr::Kind::TypeWitnessDeriveNullable;
                                drv->loc = node.loc;
                                drv->type = witnessType;
                                drv->operand = std::move(witArg);
                                witArg = std::move(drv);
                            }
                        }
                    }
                    if (!witArg) {
                        TypeId targetTid = INVALID_TYPE_ID;
                        if (node.genericCall && r < node.genericCall->arguments.size() && mod.types.isValid(node.genericCall->arguments[r])) {
                            targetTid = node.genericCall->arguments[r];
                        } else if (r < callee.canonicalArguments.size()) {
                            targetTid = callee.canonicalArguments[r];
                        } else {
                            diagError(m_currentFile, node.loc, "missing generic type context at call");
                            continue;
                        }
                        witArg = makeContext(targetTid, contextArgumentSym(node, r), curEnv, node.loc);
                    }
                    node.callArgs.push_back(HirCallArgInit{ws.physicalParamIndex, std::move(witArg)});
                }
                if (node.genericCall) {
                    auto gc = std::make_shared<HirGenericCall>(*node.genericCall);
                    for (size_t i = 0; i < slots.size(); ++i) {
                        gc->parameters.push_back(witnessType);
                    }
                    node.genericCall = std::move(gc);
                }
            }
        }
    };

    for (size_t fid = 0; fid < mod.functions.size(); ++fid) {
        auto& fn = mod.functions[fid];
        if (!fn.body) {
            continue;
        }
        localFuncWitnesses.clear();
        WitnessEnv rootEnv;
        for (const auto& ws : perFnWitnessSlots[fid]) {
            const auto key = allocators[fid] ? (fn.isCtor ? selfKey : arrayKey) : ws.logicalTypeParamIndex;
            rootEnv[key] = WitnessAccess{WitnessAccess::Kind::Param, ws.physicalParamIndex, fn.ownerStructType};
        }
        // 接口默认成员从接收者投影到声明接口，再取该接口的形参，不能直接按实现类的形参顺序取值
        if (hasGenericIdentity(mod.types, fn.ownerStructType) && (allocators[fid] || (fn.isClassMethod && !fn.params.empty()))) {
            const auto& info = mod.types.get(fn.ownerStructType);
            for (uint32_t k = 0; k < info.genericDisplayArgs.size(); ++k) {
                if (allocators[fid])
                    rootEnv[ownerKey | k] = WitnessAccess{WitnessAccess::Kind::Owner, rootEnv.at(selfKey).slotOrField, fn.ownerStructType, k};
                else
                    rootEnv[ownerKey | k] = WitnessAccess{WitnessAccess::Kind::Receiver, 0u, fn.ownerStructType, k};
            }
        }
        if ((fn.isStructMethod || fn.isCtor) && !fn.params.empty()) {
            const auto it = m_structs.find(fn.ownerStructType);
            if (it != m_structs.end() && arrayBackedOwner(mod.types, m_symTypes, fn.ownerStructType, symDeclOf(it->second.astDecl), it->second.astDecl, it->second.fieldSymTypes)) {
                const auto field = mod.types.get(fn.ownerStructType).fields.front().type;
                if (!fn.isCtor)
                    rootEnv[ownerKey] = WitnessAccess{WitnessAccess::Kind::ArrayField, 0u, fn.ownerStructType};
                else if (fid == it->second.primaryCtorFuncId)
                    rootEnv[ownerKey] = WitnessAccess{WitnessAccess::Kind::Receiver, 0u, field};
            }
        }
        if (rootEnv.contains(ownerKey))
            prepareLocalCaptures(fn, rootEnv);
        rewriteNode(rewriteNode, *fn.body, rootEnv, 0u);
    }
    WitnessEnv emptyEnv;
    for (auto& g : mod.globals) {
        if (g.initExpr) {
            localFuncWitnesses.clear();
            rewriteNode(rewriteNode, *g.initExpr, emptyEnv, 0u);
        }
    }
    m_types = mod.types;
}

} // namespace yk
