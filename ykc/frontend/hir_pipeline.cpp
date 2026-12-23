#include "frontend/typechecker.hpp"
#include "frontend/hir_inliner.hpp"
#include "frontend/hir_visit.hpp"
#include "frontend/hir_verify.hpp"
#include <chrono>
#include <algorithm>
#include <map>
#include <set>

namespace yk {
void TypeChecker::prepareTemplates(HirModule& mod) {
    std::unordered_map<const AstFuncDecl*, uint32_t> ids;
    auto makeFuncTemplateKey = [&](const AstFuncDecl& decl, const std::string& ownerMod, const std::string& ownerNs, TypeId ownerStructType) -> std::string {
        if (decl.typeParams.empty()) {
            return {};
        }
        std::string ns = ownerNs.empty() ? (ownerMod.empty() ? m_moduleName : ownerMod) : ownerNs;
        std::string prefix;
        if (m_types.isValid(ownerStructType)) {
            prefix = m_types.get(m_types.canonicalOf(ownerStructType)).mangleName + ".";
        }
        return genericFunctionKey("gfunc:" + ns + "::" + prefix + decl.name, decl);
    };
    auto add = [&](const AstFuncDecl& decl, const std::string& file, bool dep, bool published, const std::string& ownerMod, const std::string& ownerNs, TypeId ownerStructType) {
        auto [it, fresh] = ids.try_emplace(&decl, static_cast<uint32_t>(mod.templates.size()));
        if (fresh) {
            std::vector<bool> rtReq(decl.typeParams.size(), false);
            if (auto fsIt = m_declParamForceSpecialize.find(&decl); fsIt != m_declParamForceSpecialize.end()) {
                rtReq = fsIt->second;
            }
            std::vector<bool> witReq(decl.typeParams.size(), false);
            if (auto pwIt = m_declParamNeedsWitness.find(&decl); pwIt != m_declParamNeedsWitness.end()) {
                witReq = pwIt->second;
            }
            std::string effMod = ownerMod.empty() ? m_moduleName : ownerMod;
            std::string effNs = ownerNs.empty() ? effMod : ownerNs;
            mod.templates.push_back(HirTemplate{decl.name,
                                                file,
                                                decl.loc,
                                                decl.typeParams,
                                                decl.whereConstraints,
                                                {},
                                                dep,
                                                published || decl.visibility == AstVisibility::Public,
                                                false,
                                                0u,
                                                {},
                                                makeFuncTemplateKey(decl, effMod, effNs, ownerStructType),
                                                effMod,
                                                effNs,
                                                std::move(rtReq),
                                                std::move(witReq)});
        }
        return it->second;
    };
    // 源码 AST 仅在检查期间借用，返回的模块持有自己的模板元数据
    for (auto& fn : mod.functions) {
        const auto& sig = m_funcSigs[fn.id];
        if (!sig.astDecl)
            continue;
        bool genericOwner = m_types.isValid(sig.ownerStructType) && !m_types.get(sig.ownerStructType).genericBaseName.empty();
        if (!sig.isInline && sig.astDecl->typeParams.empty() && !genericOwner)
            continue;
        fn.templateId = add(*sig.astDecl, sig.sourceFile, sig.isDep || (!sig.ownerModule.empty() && sig.ownerModule != m_moduleName), sig.isPublishedApi, sig.ownerModule, sig.ownerNamespace, sig.ownerStructType);
        mod.templates[fn.templateId].instances.push_back(fn.id);
    }
    auto addUnused = [&](const auto& groups, TypeId ownerStructType) {
        for (auto& [name, list] : groups)
            for (auto& t : list)
                if (t.astDecl && !t.isDep)
                    add(*t.astDecl, t.sourceFile, false, t.isPublishedApi, t.ownerModule, t.ownerNamespace, ownerStructType);
    };
    addUnused(m_genericFuncs, INVALID_TYPE_ID);
    addUnused(m_genericExtFuncs, INVALID_TYPE_ID);
    for (auto& [id, meta] : m_structs)
        if (!meta.isDep)
            addUnused(meta.genericMethods, id);
    std::unordered_map<const AstTypeDecl*, uint32_t> typeIds;
    for (auto& [name, list] : m_genericTypes)
        for (auto& t : list)
            if (!t.isDep && t.astDecl) {
                auto& d = *t.astDecl;
                std::string effMod = t.ownerModule.empty() ? m_moduleName : t.ownerModule;
                std::string effNs = t.ownerNamespace.empty() ? effMod : t.ownerNamespace;
                typeIds.emplace(&d, static_cast<uint32_t>(mod.templates.size()));
                mod.templates.push_back(HirTemplate{t.name,
                                                    t.sourceFile,
                                                    d.loc,
                                                    d.typeParams,
                                                    d.whereConstraints,
                                                    {},
                                                    false,
                                                    t.isPublishedApi || d.visibility == AstVisibility::Public,
                                                    true,
                                                    0u,
                                                    {},
                                                    "gtype:" + effNs + "::" + t.name,
                                                    effMod,
                                                    effNs,
                                                    t.paramNeedsRuntimeType,
                                                    {}});
            }
    // 按声明身份关联，避免不同命名空间的同名模板混用，成员通过 ownerStructType 关联到所属实例
    auto collectTypes = [&](const auto& entries) {
        for (const auto& [id, meta] : entries) {
            auto it = typeIds.find(meta.astDecl);
            if (it != typeIds.end())
                mod.templates[it->second].typeInstances.push_back(id);
        }
    };
    collectTypes(m_structs);
    collectTypes(m_interfaces);
    for (auto& t : mod.templates)
        if (t.typeDeclaration)
            std::sort(t.typeInstances.begin(), t.typeInstances.end());
}

namespace {
// 无签名变化时，实例键与函数编号保持稳定。发生编辑时保守刷新所有已检查实例，
// 包括通过普通函数间接依赖该模板的实例，避免复用旧展开体。
void transformTemplates(HirModule& mod, const TemplateTransform& transform, DiagnosticEngine& diag) {
    if (!transform)
        return;
    std::vector<std::vector<TemplateEdit>> edits(mod.templates.size());
    bool changed = false;
    for (size_t i = 0; i < mod.templates.size(); ++i) {
        auto& t = mod.templates[i];
        if (t.dependency || t.instances.empty())
            continue;
        const auto it = std::find_if(t.instances.begin(), t.instances.end(), [&](auto id) { return mod.functions[id].body != nullptr; });
        if (it == t.instances.end())
            continue;
        edits[i] = transform(t, mod.functions[*it], mod);
        changed |= !edits[i].empty();
    }
    if (!changed)
        return;
    HirBuilder builder(mod.types);
    for (size_t i = 0; i < mod.templates.size(); ++i) {
        auto& t = mod.templates[i];
        if (t.dependency || t.instances.empty())
            continue;
        ++t.revision;
        for (auto id : t.instances) {
            auto& f = mod.functions[id];
            f.instanceRevision = t.revision;
            if (!f.body)
                continue;
            auto fresh = cloneHir(*f.body);
            for (auto& edit : edits[i]) {
                size_t matches = 0;
                auto apply = [&]<class T>(T& slot) {
                    if constexpr (std::is_same_v<T, std::unique_ptr<HirExpr>>) {
                        if (edit.replacement && slot->loc.offset == edit.target.offset && slot->loc.length == edit.target.length && slot->type == edit.replacement->type) {
                            matches += builder.replace(slot, cloneHir(*edit.replacement));
                        }
                    }
                };
                transformHir(*fresh, apply, [](const auto&) { return true; });
                apply(fresh);
                if (matches != 1) {
                    diag.error(t.sourceFile, edit.target, "invalid template replacement");
                    return;
                }
            }
            f.body = std::move(fresh);
        }
    }
    verifyHir(mod, diag, {}, false);
}
} // namespace

HirModule TypeChecker::checkFiles(const std::vector<ModuleFileInput>& files, const TemplateTransform& transform, HirTimings* timings) {
    HirModule mod;
    m_timings = timings;
    checkLogicalInput(files, mod);
    if (!m_diag.hasErrors())
        transformTemplates(mod, transform, m_diag);
    if (!m_diag.hasErrors())
        finishHir(mod, timings);
    m_timings = nullptr;
    return mod;
}

void TypeChecker::checkLogicalInput(const std::vector<ModuleFileInput>& files, HirModule& mod) {
    checkDeclarations(files, mod);
    if (!m_diag.hasErrors() && !m_planned) {
        // 不涉及共享时，只有插件视图和实际复用的泛型体需要符号检查。
        auto exported = [](auto& map) {
            for (auto& [name, list] : map)
                for (auto& t : list)
                    if (!t.isDep && (t.astDecl->visibility == AstVisibility::Public || t.isPublishedApi))
                        return true;
            return false;
        };
        auto defaults = std::ranges::any_of(m_funcSigs, [](auto& s) { return !s.isDep && (s.visibility == AstVisibility::Public || s.isPublishedApi) && std::ranges::any_of(s.paramDefaults, [](auto e) { return e != nullptr; }); });
        bool methods = std::ranges::any_of(m_structs, [&](auto& entry) { return !entry.second.isDep && exported(entry.second.genericMethods); });
        if (defaults || methods || !m_defaultUses.empty() || m_observing || m_logical || exported(m_genericTypes) || !m_importTypes.empty() || exported(m_genericFuncs) || exported(m_genericExtFuncs) || !m_importGenericFunctions.empty()) {
            m_planned = true;
            planSharing(files, false);
        }
    }
    if (!m_diag.hasErrors())
        synthesizeModuleAccessors(mod);
    mod.types = m_types;
    if (m_diag.hasErrors())
        return;
    for (auto& [id, iface] : m_interfaces) {
        if (mod.types.isValid(id)) {
            auto& slots = mod.interfaceSlotCounts[mod.types.get(id).typeHash];
            slots = std::max(slots, iface.slots.size());
        }
    }
    prepareTemplates(mod);
    if (!m_diag.hasErrors())
        materializeTypeWitnesses(mod);
}

void TypeChecker::prepareCallee(uint32_t id) {
    if (id < m_funcSigs.size() && id < m_funcChecked.size() && !m_funcChecked[id] && m_funcSigs[id].astDecl && !m_funcSigs[id].checking)
        checkFunction(id, *m_hirMod);
}

// 插件构造的调用和隐藏参数的提供调用在检查之后物化。按逻辑变换逐个补齐被调声明，与源码调用的准备结果相同
// 提供函数按被调方登记，传播时可能不实际调用，只多检查一个无参函数体；契约仍按物化后的代码登记
void TypeChecker::prepareLogicalDependencies(HirModule& mod) {
    std::unordered_map<const AstFuncDecl*, const LogicalFunction*> logical;
    for (auto& f : m_logical->functions)
        logical.emplace(f.declaration, &f);
    std::unordered_map<const AstFuncDecl*, uint32_t> entries;
    for (uint32_t id = 0; id < m_funcSigs.size(); ++id)
        if (m_funcSigs[id].astDecl)
            entries.try_emplace(m_funcSigs[id].astDecl, id);
    auto entry = [&](uint32_t index) {
        auto it = entries.find(m_logical->functions.at(index).declaration);
        return it == entries.end() ? INVALID_LIR_ID : it->second;
    };
    std::map<std::pair<uint64_t, uint32_t>, uint32_t> slots;
    for (auto& [id, iface] : m_interfaces)
        for (auto& method : iface.abstractMethods)
            if (auto it = logical.find(method.astDecl); it != logical.end() && it->second->provider != INVALID_LIR_ID)
                slots.emplace(std::pair{m_types.get(id).typeHash, method.slotIdx}, it->second->provider);
    std::vector<uint32_t> callees;
    auto use = [&](uint32_t id) {
        callees.push_back(id);
        if (id >= m_funcSigs.size())
            return;
        if (auto it = logical.find(m_funcSigs[id].astDecl); it != logical.end() && it->second->provider != INVALID_LIR_ID)
            callees.push_back(entry(it->second->provider));
    };
    auto built = [&](auto& self, const BuiltExpr& e) -> void {
        if (e.op == YK_BUILD_CALL)
            use(entry(e.target));
        for (auto& operand : e.operands)
            self(self, operand);
    };
    auto collect = [&](const auto& root) {
        walkHir(root, [&]<class N>(const N& n) {
            if constexpr (std::is_same_v<N, HirExpr>) {
                if (n.kind == HirExpr::Kind::Call || n.kind == HirExpr::Kind::MethodCall)
                    use(n.symbolId);
                else if (n.kind == HirExpr::Kind::VirtualCall)
                    if (auto it = slots.find({n.vcallIfaceHash, n.vcallSlotIdx}); it != slots.end())
                        use(entry(it->second));
            }
            return true;
        });
    };
    for (auto& g : mod.globals)
        if (g.initExpr)
            collect(*g.initExpr);
    std::vector<char> visited;
    for (bool progress = true; progress;) {
        progress = false;
        for (uint32_t id = 0; id < mod.functions.size(); ++id) {
            bool checked = id < m_funcChecked.size() && m_funcChecked[id];
            if ((id < visited.size() && visited[id]) || (!checked && !mod.functions[id].body))
                continue;
            visited.resize(mod.functions.size());
            visited[id] = 1;
            progress = true;
            if (auto it = id < m_funcSigs.size() ? logical.find(m_funcSigs[id].astDecl) : logical.end(); it != logical.end())
                for (auto& layer : it->second->layers) {
                    built(built, layer.value);
                    if (layer.condition)
                        built(built, *layer.condition);
                }
            if (mod.functions[id].body)
                collect(*mod.functions[id].body);
            for (auto callee : std::exchange(callees, {}))
                prepareCallee(callee);
            drainPendingGenericInstantiations(mod);
        }
    }
}

// 依赖契约按最终可达代码细粒度分类登记（B8-2）：从当前模块入口函数与全局初值出发，沿 inline 展开与本地特化函数传递
void TypeChecker::recordExpansionContracts(HirModule& mod) {
    mod.sharedGenericCallDeps.clear();
    mod.specializedGenericDeps.clear();
    mod.embeddedBodyDeps.clear();
    m_pendingSharedGenericCalls.clear();
    m_importDefaults.clear();
    m_importFunctions.clear();

    std::vector<char> visitedFn(mod.functions.size(), 0);
    std::vector<uint32_t> pendingFns;
    std::unordered_set<TypeId> visitedExactTypes;
    std::unordered_set<TypeId> visitedCanonTypes;
    std::unordered_map<uint64_t, TypeId> interfaces;
    for (auto& [id, iface] : m_interfaces)
        interfaces.emplace(m_types.get(id).typeHash, id);

    auto enqueueFn = [&](uint32_t fid) {
        if (fid < mod.functions.size() && mod.functions[fid].body != nullptr && !visitedFn[fid]) {
            visitedFn[fid] = 1;
            pendingFns.push_back(fid);
        }
    };
    auto formatLogicalArgs = [&](const std::vector<TypeId>& args) {
        std::vector<std::string> out;
        out.reserve(args.size());
        for (TypeId t : args) {
            out.push_back(logicalSignature(t));
        }
        return out;
    };
    auto computeGenericFuncContractKey = [&](const FuncSig& sig) -> std::string {
        if (sig.astDecl == nullptr || sig.astDecl->typeParams.empty()) {
            return {};
        }
        std::string ns = sig.ownerNamespace.empty() ? sig.ownerModule : sig.ownerNamespace;
        if (m_types.isValid(sig.ownerStructType)) {
            TypeId canonOwner = m_types.canonicalOf(sig.ownerStructType);
            if (!m_types.get(canonOwner).genericBaseName.empty()) {
                auto sit = m_structs.find(canonOwner);
                if (sit == m_structs.end() || !sit->second.isDep) {
                    return {};
                }
            }
            return genericFunctionKey("gfunc:" + ns + "::" + m_types.get(canonOwner).mangleName + "." + sig.astDecl->name, *sig.astDecl);
        }
        return genericFunctionKey("gfunc:" + ns + "::" + sig.astDecl->name, *sig.astDecl);
    };

    auto visitType = [&](auto& self, TypeId tid) -> void {
        if (!m_types.isValid(tid) || !visitedExactTypes.insert(tid).second) {
            return;
        }
        const TypeInfo& exactTi = m_types.get(tid);
        if (exactTi.kind == TypeKind::Nullable || exactTi.kind == TypeKind::InlineArray || exactTi.kind == TypeKind::Range || exactTi.kind == TypeKind::RawArray) {
            self(self, exactTi.elemType);
            return;
        }
        if (exactTi.kind == TypeKind::Function) {
            for (TypeId pt : exactTi.funcParamTypes) {
                self(self, pt);
            }
            self(self, exactTi.funcReturnType);
            return;
        }
        for (TypeId ga : exactTi.genericDisplayArgs) {
            self(self, ga);
        }
        TypeId canon = m_types.canonicalOf(tid);
        const TypeInfo& canonTi = m_types.get(canon);
        if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
            const auto& smeta = sit->second;
            if (!canonTi.genericBaseName.empty() && smeta.astDecl != nullptr && !smeta.ownerModule.empty() && smeta.ownerModule != m_moduleName && (smeta.visibility == AstVisibility::Public || smeta.isPublishedApi)) {
                std::string ns = smeta.ownerNamespace.empty() ? smeta.ownerModule : smeta.ownerNamespace;
                std::string tkey = "gtype:" + ns + "::" + canonTi.genericBaseName;
                auto largs = formatLogicalArgs(exactTi.genericDisplayArgs);
                if (smeta.isDep) {
                    m_pendingSharedGenericCalls.push_back(PendingSharedGenericCall{INVALID_LIR_ID, canon, smeta.ownerModule, std::move(tkey), std::move(largs), nullptr, smeta.astDecl});
                } else {
                    mod.specializedGenericDeps.push_back(HirSpecializedGenericDep{smeta.ownerModule, std::move(tkey), std::move(largs), bodyFingerprint(*smeta.astDecl), true});
                }
            }
            if (visitedCanonTypes.insert(canon).second) {
                for (const auto& f : canonTi.fields) {
                    self(self, f.type);
                }
                for (const auto& ev : canonTi.enumVariants) {
                    for (const auto& ef : ev.fields) {
                        self(self, ef.type);
                    }
                }
                for (TypeId iid : canonTi.implementedInterfaces) {
                    self(self, iid);
                }
                if (!smeta.isDep) {
                    if (canonTi.hasBaseVTable) {
                        for (uint32_t mfid : canonTi.baseVTable) {
                            enqueueFn(mfid);
                        }
                    }
                    for (const auto& iti : canonTi.itable) {
                        for (uint32_t mfid : iti.methodFuncIds) {
                            enqueueFn(mfid);
                        }
                    }
                }
            }
        } else if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
            const auto& imeta = iit->second;
            if (!canonTi.genericBaseName.empty() && imeta.astDecl != nullptr && !imeta.ownerModule.empty() && imeta.ownerModule != m_moduleName && (imeta.visibility == AstVisibility::Public || imeta.isPublishedApi)) {
                std::string ns = imeta.ownerNamespace.empty() ? imeta.ownerModule : imeta.ownerNamespace;
                std::string tkey = "gtype:" + ns + "::" + canonTi.genericBaseName;
                auto largs = formatLogicalArgs(exactTi.genericDisplayArgs);
                bool hasSpec = std::ranges::find(canonTi.genericArgIsShared, false) != canonTi.genericArgIsShared.end();
                if (!hasSpec && imeta.isDep) {
                    m_pendingSharedGenericCalls.push_back(PendingSharedGenericCall{INVALID_LIR_ID, canon, imeta.ownerModule, std::move(tkey), std::move(largs), nullptr, imeta.astDecl});
                } else {
                    mod.specializedGenericDeps.push_back(HirSpecializedGenericDep{imeta.ownerModule, std::move(tkey), std::move(largs), bodyFingerprint(*imeta.astDecl), true});
                }
            }
            if (visitedCanonTypes.insert(canon).second) {
                for (TypeId sup : imeta.allSupers) {
                    self(self, sup);
                }
            }
        }
    };
    auto markType = [&](TypeId t) { visitType(visitType, t); };

    auto registerDefault = [&](const std::string& module, const std::string& key, const AstExpr* value, const std::string& file, SourceLoc loc, const std::string& name) {
        if (key.empty())
            m_diag.error(file, loc, "internal error: cannot name the default argument contract of '" + name + "'");
        else
            m_importDefaults[module + "|" + key] = value;
    };
    auto dispatched = [&](const HirExpr& n) {
        auto id = interfaces.find(n.vcallIfaceHash);
        if (id == interfaces.end())
            return;
        auto& iface = m_interfaces.at(id->second);
        auto method = std::ranges::find_if(iface.abstractMethods, [&](auto& m) { return m.slotIdx == n.vcallSlotIdx && m.declaringInterface == id->second; });
        if (iface.ownerModule.empty() || iface.ownerModule == m_moduleName || method == iface.abstractMethods.end())
            return;
        for (auto& arg : n.callArgs) {
            if (!arg.defaultSlot)
                continue;
            // 接口方法的默认值表不含接收器，声明槽号从 1 开始
            auto slot = *arg.defaultSlot;
            if (slot == 0 || slot > method->paramDefaults.size() || !method->paramDefaults[slot - 1]) {
                m_diag.error(iface.sourceFile, n.loc, "internal error: invalid default argument slot for '" + method->name + "'");
                continue;
            }
            registerDefault(iface.ownerModule, interfaceDefaultKey(id->second, *method, slot), method->paramDefaults[slot - 1], iface.sourceFile, n.loc, method->name);
        }
    };
    auto visitExprTree = [&](const HirExpr& root) {
        walkHir(root, [&]<class N>(const N& n) {
            if constexpr (std::is_same_v<N, HirExpr>) {
                markType(n.type);
                markType(n.castTargetType);
                markType(n.closureEnvType);
                for (const auto& entry : n.whenEntries) {
                    for (const auto& c : entry.conditions) {
                        markType(c.targetType);
                    }
                }
                if (n.genericCall) {
                    for (TypeId ga : n.genericCall->arguments) {
                        markType(ga);
                    }
                }
                if (n.kind == HirExpr::Kind::VirtualCall)
                    dispatched(n);
                bool call = n.kind == HirExpr::Kind::Call || n.kind == HirExpr::Kind::MethodCall || n.kind == HirExpr::Kind::StructConstruct;
                if (!call || n.symbolId >= mod.functions.size() || n.symbolId >= m_funcSigs.size())
                    return true;
                auto& callee = mod.functions[n.symbolId];
                auto& sig = m_funcSigs[n.symbolId];
                if (!sig.ownerModule.empty() && sig.ownerModule != m_moduleName) {
                    for (auto& arg : n.callArgs) {
                        if (!arg.defaultSlot)
                            continue;
                        auto slot = *arg.defaultSlot;
                        if (slot >= sig.paramDefaults.size() || !sig.paramDefaults[slot]) {
                            m_diag.error(callee.sourceFile, n.loc, "internal error: invalid default argument slot for '" + callee.name + "'");
                            continue;
                        }
                        registerDefault(sig.ownerModule, defaultContractKey(sig, slot), sig.paramDefaults[slot], callee.sourceFile, n.loc, callee.name);
                    }
                    if (sig.isInline) {
                        if (sig.astDecl && sig.astDecl->typeParams.empty() && (!m_types.isValid(sig.ownerStructType) || m_types.get(sig.ownerStructType).genericBaseName.empty())) {
                            deferBody(sig.ownerModule, "inline:" + computeFuncExportSymbolKey(sig), *sig.astDecl);
                        } else if (sig.astDecl && !sig.astDecl->typeParams.empty()) {
                            std::string gkey = computeGenericFuncContractKey(sig);
                            if (!gkey.empty()) {
                                deferBody(sig.ownerModule, gkey, *sig.astDecl);
                            } else if (m_types.isValid(sig.ownerStructType)) {
                                TypeId canonOwner = m_types.canonicalOf(sig.ownerStructType);
                                if (auto sit = m_structs.find(canonOwner); sit != m_structs.end() && sit->second.astDecl != nullptr) {
                                    auto tkey = genericTypeContractKey(*sit->second.astDecl);
                                    if (!tkey.empty()) {
                                        mod.embeddedBodyDeps.push_back(HirEmbeddedBodyDep{HirEmbeddedBodyDep::Kind::InlineFunc, sig.ownerModule, std::move(tkey), bodyFingerprint(*sit->second.astDecl)});
                                    }
                                }
                            }
                        } else if (m_types.isValid(sig.ownerStructType) && !m_types.get(sig.ownerStructType).genericBaseName.empty()) {
                            TypeId canonOwner = m_types.canonicalOf(sig.ownerStructType);
                            if (auto sit = m_structs.find(canonOwner); sit != m_structs.end() && sit->second.astDecl != nullptr) {
                                auto tkey = genericTypeContractKey(*sit->second.astDecl);
                                if (!tkey.empty()) {
                                    mod.embeddedBodyDeps.push_back(HirEmbeddedBodyDep{HirEmbeddedBodyDep::Kind::InlineFunc, sig.ownerModule, std::move(tkey), bodyFingerprint(*sit->second.astDecl)});
                                }
                            }
                        }
                    } else if (sig.astDecl && !sig.astDecl->typeParams.empty()) {
                        std::string gkey = computeGenericFuncContractKey(sig);
                        if (!gkey.empty()) {
                            std::vector<TypeId> rawArgs = (n.genericCall && !n.genericCall->arguments.empty()) ? n.genericCall->arguments : callee.canonicalArguments;
                            auto largs = formatLogicalArgs(rawArgs);
                            if (callee.isImported) {
                                m_pendingSharedGenericCalls.push_back(PendingSharedGenericCall{n.symbolId, INVALID_TYPE_ID, sig.ownerModule, std::move(gkey), std::move(largs), sig.astDecl, nullptr});
                            } else if (callee.body != nullptr) {
                                mod.specializedGenericDeps.push_back(HirSpecializedGenericDep{sig.ownerModule, std::move(gkey), std::move(largs), bodyFingerprint(*sig.astDecl), false});
                            }
                        }
                    }
                }
                enqueueFn(n.symbolId);
            } else if constexpr (std::is_same_v<N, HirStmt>) {
                markType(n.varType);
                markType(n.forElemType);
                markType(n.forIterObjType);
                for (const auto& d : n.destructureItems) {
                    markType(d.varType);
                }
            } else if constexpr (std::is_same_v<N, HirLValue>) {
                markType(n.rootType);
                for (const auto& step : n.steps) {
                    markType(step.resultType);
                }
            } else if constexpr (std::is_same_v<N, HirFunction>) {
                markType(n.returnType);
                for (const auto& p : n.params) {
                    markType(p.type);
                }
            }
            return true;
        });
    };

    for (TypeId tid : m_typeOrder) {
        TypeId canon = m_types.canonicalOf(tid);
        auto sit = m_structs.find(canon);
        if (sit == m_structs.end() || sit->second.isDep || (!sit->second.ownerModule.empty() && sit->second.ownerModule != m_moduleName)) {
            continue;
        }
        markType(tid);
    }
    for (auto& f : mod.functions) {
        if (f.isBuiltin || f.isPrelude || f.isInline || !f.body) {
            continue;
        }
        const auto& sig = m_funcSigs[f.id];
        if (sig.ownerModule.empty() || sig.ownerModule == m_moduleName) {
            enqueueFn(f.id);
        }
    }
    for (auto& g : mod.globals) {
        markType(g.type);
        if (g.initExpr)
            visitExprTree(*g.initExpr);
    }
    while (!pendingFns.empty()) {
        uint32_t fid = pendingFns.back();
        pendingFns.pop_back();
        const auto& fn = mod.functions[fid];
        markType(fn.returnType);
        for (const auto& p : fn.params) {
            markType(p.type);
        }
        if (fn.body) {
            visitExprTree(*fn.body);
        }
    }
}

void TypeChecker::finishBodyProof(HirFunction& fn) {
    fn.hasUnprovenBodyRelation = !m_state.bodyRelations.empty();
    if (hasErasedSymParamInScope() || fn.hasUnprovenBodyRelation) {
        fn.bodyProofId = static_cast<uint32_t>(m_bodyProofs.size());
        m_bodyProofs.push_back({m_symTypeParamStack, std::move(m_state.bodyRelations)});
    }
    m_state.bodyRelations.clear();
}

// 只在正式 HIR 上建反向边。函数编号与逻辑声明身份分开，闭包和局部函数有独立的执行入口
void TypeChecker::propagateBodyProofs(HirModule& mod) {
    if (m_bodyProofs.empty())
        return;
    struct Edge {
        HirFunction* caller;
        const HirExpr* call;
    };
    struct Node {
        std::vector<Edge> users;
        std::vector<const HirExpr*> bindings;
        std::set<BodyRelation> requirements;
        bool overflow = false;
    };
    std::unordered_map<HirFunction*, Node> graph;
    std::vector<std::pair<HirFunction*, BodyRelation>> pending;
    const BodyRelation opaque{m_symTypes.unknown(), m_symTypes.unknown()};
    auto add = [&](HirFunction* fn, BodyRelation r) {
        auto& node = graph[fn];
        if (node.overflow || !node.requirements.insert(r).second)
            return;
        // 循环可不断包装类型。限制每个入口的不同条件数，溢出沿反向边传播，禁止复用
        size_t remaining = 256;
        auto fits = [&](auto& self, SymTypeId id) -> bool {
            if (!m_symTypes.isValid(id))
                return true;
            if (remaining == 0)
                return false;
            --remaining;
            const auto& type = m_symTypes.get(id);
            if (!self(self, type.elem) || !self(self, type.ret))
                return false;
            for (auto arg : type.args)
                if (!self(self, arg))
                    return false;
            return true;
        };
        if (node.requirements.size() > 64 || !fits(fits, r.first) || !fits(fits, r.second))
            node.overflow = true;
        pending.emplace_back(fn, r);
    };
    // 构造时还要兑现此后仅由接收者决定的入口前提，覆盖经接口逃逸后才调用的方法
    std::unordered_map<TypeId, std::vector<HirFunction*>> members;
    for (auto& fn : mod.functions) {
        if (fn.bodyProofId < m_bodyProofs.size() && !fn.isCtor && m_types.isValid(fn.ownerStructType) && fn.canonicalArguments.empty())
            members[m_types.canonicalOf(fn.ownerStructType)].push_back(&fn);
    }
    std::unordered_map<uint32_t, HirFunction*> locals;
    std::vector<std::pair<HirFunction*, uint32_t>> localCalls;
    auto scan = [&](auto& self, auto& n, HirFunction* host) -> void {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, HirFunction>) {
            if (host)
                graph[&n].users.push_back({host, nullptr});
            if (n.bodyProofId < m_bodyProofs.size()) {
                for (auto r : m_bodyProofs[n.bodyProofId].local)
                    add(&n, r);
            } else if (!host) {
                return;
            }
            host = &n;
        } else if constexpr (std::is_same_v<T, HirStmt>) {
            if (n.localFunc)
                locals.emplace(n.localFunc->id, n.localFunc.get());
        } else if constexpr (std::is_same_v<T, HirExpr>) {
            using K = HirExpr::Kind;
            if (host && n.kind == K::LocalFuncCall)
                localCalls.emplace_back(host, n.symbolId);
            if (host && (n.kind == K::DataCopyCall || n.kind == K::Call || n.kind == K::MethodCall || n.kind == K::StructConstruct || (n.kind == K::PropGetCall && !n.isVirtualProp)) && n.symbolId < mod.functions.size()) {
                auto& target = mod.functions[n.symbolId];
                graph[&target].users.push_back({host, &n});
                if (n.genericCall || target.isCtor || n.object)
                    graph[host].bindings.push_back(&n);
                if (target.isCtor && m_types.isValid(target.ownerStructType)) {
                    auto it = members.find(m_types.canonicalOf(target.ownerStructType));
                    if (it != members.end())
                        for (auto* member : it->second)
                            graph[member].users.push_back({host, &n});
                }
                if (target.isImported && (n.genericCall || target.isCtor))
                    add(host, opaque);
            }
            // 接口槽与闭包调用沿用已绑定接收者或捕获的契约，不在调用时重新指定所属类型形参
            if (host && n.kind == K::VirtualCall && n.genericCall && !n.genericCall->arguments.empty()) {
                graph[host].overflow = true;
                pending.emplace_back(host, opaque);
            }
        } else if constexpr (std::is_same_v<T, HirLValue>) {
            auto link = [&](uint32_t id) {
                if (host && id < mod.functions.size())
                    graph[&mod.functions[id]].users.push_back({host, nullptr});
            };
            link(n.delegateGetFuncId);
            link(n.delegateSetFuncId);
            for (auto& step : n.steps) {
                link(step.getterFuncId);
                link(step.setterFuncId);
            }
        }
        hirChildren(n, [&](auto& child) {
            if constexpr (requires { child.get(); }) {
                if (child)
                    self(self, *child, host);
            } else
                self(self, child, host);
        });
    };
    for (auto& fn : mod.functions)
        scan(scan, fn, nullptr);
    for (auto& global : mod.globals)
        scan(scan, global, nullptr);
    // 局部声明按检查器分配的身份关联，先收齐再连接，允许递归
    for (auto [caller, id] : localCalls) {
        auto target = locals.find(id);
        if (target != locals.end())
            graph[target->second].users.push_back({caller, nullptr});
        else
            add(caller, opaque);
    }
    for (size_t i = 0; i < pending.size(); ++i) {
        auto [target, rel] = pending[i];
        for (auto [caller, call] : graph.at(target).users) {
            if (graph.at(target).overflow) {
                if (!graph[caller].overflow) {
                    graph[caller].overflow = true;
                    pending.emplace_back(caller, opaque);
                }
                continue;
            }
            if (caller->bodyProofId >= m_bodyProofs.size() || !call) {
                add(caller, rel);
                continue;
            }
            SymEnvironment env(*this, m_bodyProofs[caller->bodyProofId].scope, true);
            auto mapType = [&](SymTypeId sym) {
                const auto receiver = call->object ? symTypeOf(*call->object) : mod.functions[call->symbolId].isCtor ? call->symType : INVALID_SYM_TYPE_ID;
                auto subst = makeOwnerSubst(sym, receiver, target->ownerStructType);
                if (call->symbolId < m_funcSigs.size() && !mod.functions[call->symbolId].isCtor) {
                    auto decl = symDeclOf(m_funcSigs[call->symbolId].astDecl);
                    auto args = call->bodySubst ? call->bodySubst->find(decl) : nullptr;
                    subst.bind(decl, args ? *args : std::vector<SymTypeId>{});
                }
                return confineSymType(m_symTypes.substitute(sym, subst));
            };
            auto a = mapType(rel.first), b = mapType(rel.second);
            if (m_symTypes.containsUnproven(a) || m_symTypes.containsUnproven(b))
                add(caller, opaque);
            else if (!isSymSubtype(a, b))
                add(caller, {a, b});
        }
    }
    for (auto& [fn, node] : graph) {
        if (node.requirements.empty() && !node.overflow) {
            fn->bodyRequirementsProven = fn->bodyProofId < m_bodyProofs.size();
            continue;
        }
        fn->hasUnprovenBodyRelation = true;
        if (node.overflow) {
            fn->bodyRequirementHash = UINT64_MAX;
            continue;
        }
        // 驻留编号只在本次编译有效，跨版本按声明位置编码并排序
        SymEnvironment env(*this, fn->bodyProofId < m_bodyProofs.size() ? m_bodyProofs[fn->bodyProofId].scope : std::vector<SymTypeParamScope>{}, true);
        std::set<std::string> keys;
        for (auto [a, b] : node.requirements)
            keys.insert(formatSymType(a, true) + "->" + formatSymType(b, true));
        std::string key;
        for (auto& k : keys)
            key += std::to_string(k.size()) + ":" + k;
        // 未证执行体还须绑定每条调用的逻辑输入，物理指令相同不能代替实参相同
        bool complete = true;
        auto appendInput = [&](SymTypeId sym) {
            sym = confineSymType(sym);
            if (m_symTypes.containsUnproven(sym)) {
                complete = false;
                return;
            }
            auto input = formatSymType(sym, true);
            key += std::to_string(input.size()) + ":" + input;
        };
        for (const auto* call : node.bindings) {
            const auto& target = mod.functions[call->symbolId];
            key += "|";
            if (m_types.isValid(target.ownerStructType) && !m_types.get(target.ownerStructType).genericBaseName.empty()) {
                if (target.isCtor)
                    appendInput(call->symType);
                else if (call->object)
                    appendInput(symTypeOf(*call->object));
                else
                    complete = false;
            }
            if (call->genericCall && !call->genericCall->arguments.empty()) {
                const auto decl = symDeclOf(m_funcSigs[call->symbolId].astDecl);
                const auto* args = call->bodySubst ? call->bodySubst->find(decl) : nullptr;
                if (!args || args->size() != call->genericCall->arguments.size())
                    complete = false;
                else
                    for (auto arg : *args)
                        appendInput(arg);
            }
        }
        fn->bodyRequirementHash = complete ? TypeTable::computeTypeHash(key) : UINT64_MAX;
    }
}

void TypeChecker::finishHir(HirModule& mod, HirTimings* timings) {
    for (auto& t : mod.templates) {
        if (t.published && !t.dependency)
            for (auto id : t.instances) {
                auto& fn = mod.functions[id];
                if (fn.body)
                    fn.unexpandedBody = cloneHir(*fn.body);
            }
    }
    resolveInstanceOwners(mod);
    propagateBodyProofs(mod);
    recordExpansionContracts(mod);
    auto stage = [&](double HirTimings::* field, auto run) {
        if (m_diag.hasErrors())
            return;
        if (!timings) {
            run();
            return;
        }
        auto start = std::chrono::steady_clock::now();
        run();
        timings->*field = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    double priorContractMs = timings ? timings->contractMs : 0.0;
    stage(&HirTimings::inlineMs, [&] { inlineHirModule(mod, m_diag); });
    stage(&HirTimings::verifyMs, [&] { verifyHir(mod, m_diag); });
    stage(&HirTimings::contractMs, [&] { finalizeModuleContractsAndImports(mod); });
    if (timings) {
        timings->contractMs += priorContractMs;
    }
}
} // namespace yk
