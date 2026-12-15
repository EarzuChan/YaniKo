#include "frontend/typechecker.hpp"
#include "frontend/hir_inliner.hpp"
#include "frontend/hir_visit.hpp"
#include "frontend/hir_verify.hpp"
#include <chrono>
#include <algorithm>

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
    checkDeclarations(files, mod);
    if (!m_diag.hasErrors())
        synthesizeModuleAccessors(mod);
    mod.types = m_types;
    if (m_diag.hasErrors())
        return mod;
    for (auto& [id, iface] : m_interfaces) {
        if (mod.types.isValid(id)) {
            auto& slots = mod.interfaceSlotCounts[mod.types.get(id).typeHash];
            slots = std::max(slots, iface.slots.size());
        }
    }
    prepareTemplates(mod);
    transformTemplates(mod, transform, m_diag);
    if (m_diag.hasErrors())
        return mod;
    for (auto& t : mod.templates) {
        if (t.published && !t.dependency)
            for (auto id : t.instances) {
                auto& fn = mod.functions[id];
                if (fn.body)
                    fn.unexpandedBody = cloneHir(*fn.body);
            }
    }
    resolveInstanceOwners(mod);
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
    return mod;
}
} // namespace yk
