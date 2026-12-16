#include "frontend/typechecker.hpp"
#include "frontend/hir_inliner.hpp"
#include "frontend/hir_visit.hpp"
#include "frontend/hir_verify.hpp"
#include <chrono>
#include <algorithm>
#include <map>

namespace yk {
void TypeChecker::prepareTemplates(HirModule& mod) {
    std::unordered_map<const AstFuncDecl*, uint32_t> ids;
    auto add = [&](const AstFuncDecl& decl, const std::string& file, bool dep, bool published) {
        auto [it, fresh] = ids.try_emplace(&decl, static_cast<uint32_t>(mod.templates.size()));
        if (fresh)
            mod.templates.push_back({decl.name, file, decl.loc, decl.typeParams, decl.whereConstraints, {}, dep, published || decl.visibility == AstVisibility::Public});
        return it->second;
    };
    // 源码 AST 仅在检查期间借用，返回的模块持有自己的模板元数据。
    for (auto& fn : mod.functions) {
        const auto& sig = m_funcSigs[fn.id];
        if (!sig.astDecl)
            continue;
        bool genericOwner = m_types.isValid(sig.ownerStructType) && !m_types.get(sig.ownerStructType).genericBaseName.empty();
        if (!sig.isInline && sig.astDecl->typeParams.empty() && !genericOwner)
            continue;
        fn.templateId = add(*sig.astDecl, sig.sourceFile, sig.isDep || (!sig.ownerModule.empty() && sig.ownerModule != m_moduleName), sig.isPublishedApi);
        mod.templates[fn.templateId].instances.push_back(fn.id);
    }
    auto addUnused = [&](const auto& groups) {
        for (auto& [name, list] : groups)
            for (auto& t : list)
                if (t.astDecl && !t.isDep)
                    add(*t.astDecl, t.sourceFile, false, t.isPublishedApi);
    };
    addUnused(m_genericFuncs);
    addUnused(m_genericExtFuncs);
    for (auto& [id, meta] : m_structs)
        if (!meta.isDep)
            addUnused(meta.genericMethods);
    std::unordered_map<const AstTypeDecl*, uint32_t> typeIds;
    for (auto& [name, list] : m_genericTypes)
        for (auto& t : list)
            if (!t.isDep && t.astDecl) {
                auto& d = *t.astDecl;
                typeIds.emplace(&d, static_cast<uint32_t>(mod.templates.size()));
                mod.templates.push_back({t.name, t.sourceFile, d.loc, d.typeParams, d.whereConstraints, {}, false, t.isPublishedApi || d.visibility == AstVisibility::Public, true});
            }
    // 按声明身份关联，避免不同命名空间的同名模板混用。成员通过 ownerStructType 关联到所属实例。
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

// 依赖契约按最终要展开的代码登记：从生成代码的函数和全局初值出发，沿 inline 展开传递
// 源码调用、插件构造调用与物化后的提供调用都在此登记，省略实参时登记对应参数槽的默认值
void TypeChecker::recordExpansionContracts(const HirModule& mod) {
    std::vector<char> expanded(mod.functions.size());
    std::vector<const HirExpr*> pending;
    std::unordered_map<uint64_t, TypeId> interfaces;
    for (auto& [id, iface] : m_interfaces)
        interfaces.emplace(m_types.get(id).typeHash, id);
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
    auto visit = [&](const HirExpr& root) {
        walkHir(root, [&]<class N>(const N& n) {
            if constexpr (std::is_same_v<N, HirExpr>) {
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
                    if (sig.isInline && sig.astDecl && sig.astDecl->typeParams.empty() && (!m_types.isValid(sig.ownerStructType) || m_types.get(sig.ownerStructType).genericBaseName.empty()))
                        deferBody(sig.ownerModule, "inline:" + computeFuncExportSymbolKey(sig), *sig.astDecl);
                }
                if (callee.isInline && callee.body && !expanded[n.symbolId]) {
                    expanded[n.symbolId] = 1;
                    pending.push_back(callee.body.get());
                }
            }
            return true;
        });
    };
    for (auto& f : mod.functions)
        if (!f.isInline && f.body)
            visit(*f.body);
    for (auto& g : mod.globals)
        if (g.initExpr)
            visit(*g.initExpr);
    while (!pending.empty()) {
        auto* body = pending.back();
        pending.pop_back();
        visit(*body);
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
    stage(&HirTimings::inlineMs, [&] { inlineHirModule(mod, m_diag); });
    stage(&HirTimings::verifyMs, [&] { verifyHir(mod, m_diag); });
    stage(&HirTimings::contractMs, [&] { finalizeModuleContractsAndImports(mod); });
}
} // namespace yk
