#include "frontend/typechecker.hpp"
#include "frontend/hir_visit.hpp"
#include <algorithm>
#include <chrono>
namespace yk {
// 只在一次编译的相同 AST 上关联隔离检查与正式生成。物理视图可能已有相同的编码名。
std::string TypeChecker::instanceKey(const void* decl, const std::vector<TypeId>& args, TypeId owner) const {
    std::string key = std::to_string(reinterpret_cast<uintptr_t>(decl));
    if (m_types.isValid(owner))
        key += ":" + logicalSignature(owner);
    key += "/";
    for (auto t : args)
        key += ":" + logicalSignature(t);
    return key;
}

void TypeChecker::ensureSharingPlan() {
    if (!m_proof && !m_planned && !m_probingShared) {
        m_planned = true;
        planSharing(m_contractInputs, m_hirMod && m_hirMod->usesSuspend);
    }
}

bool TypeChecker::hasDefault(const AstFuncDecl& decl) {
    return std::ranges::any_of(decl.params, [](const auto& p) { return p.defaultValue != nullptr; });
}

bool TypeChecker::needsMemberInspection(const AstTypeDecl& decl) {
    auto withDefault = [](const auto& p) { return p.defaultValue != nullptr; };
    // equals 的形参可能通过别名指向自身，须按模板形参绑定后再判断是否属于对象协议
    auto inspect = [&](const AstFuncDecl& f) { return needsFunctionInspection(f) || (!decl.typeParams.empty() && f.isSuspend && f.name == "equals" && f.params.size() == 1 && !f.hasReceiver && f.typeParams.empty()); };
    return std::ranges::any_of(decl.methods, inspect) || std::ranges::any_of(decl.primaryParams, withDefault) || std::ranges::any_of(decl.secondaryCtors, [&](const auto& ctor) { return std::ranges::any_of(ctor.params, withDefault); }) ||
           (decl.companion && needsMemberInspection(*decl.companion)) || std::ranges::any_of(decl.nestedTypes, [](const auto& type) { return needsMemberInspection(*type); });
}

bool TypeChecker::hasLocalDefault() const {
    return std::ranges::any_of(m_localFuncs, [](const auto& fn) { return fn && std::ranges::any_of(fn->paramDefaults, [](auto* e) { return e != nullptr; }); });
}

void TypeChecker::reportDefaultBoundary(size_t start) {
    if (!m_defaultDiagnostics)
        return;
    for (size_t i = start; i < m_diag.items().size(); ++i) {
        const auto& error = m_diag.items()[i];
        if (error.kind == DiagnosticKind::SuspendBoundary)
            m_defaultDiagnostics->error(error.file, {error.line, error.column}, error.message, error.kind);
    }
}

void TypeChecker::planSharing(const std::vector<ModuleFileInput>& files, bool usesSuspend, bool compare) {
    m_plan = {};
    auto start = std::chrono::steady_clock::now();
    DiagnosticEngine diag(m_sourceFile);
    auto trial = std::make_unique<TypeChecker>(m_moduleName, m_sourceFile, diag);
    trial->m_probingShared = true;
    trial->m_proof = true;
    // 共享分析可能由重载试配触发，声明错误不能参与候选打分，也不能随试配回滚
    trial->m_defaultDiagnostics.emplace(m_sourceFile);
    trial->m_templatesOnly = !compare && !(usesSuspend && hasLocalDefault());
    trial->m_logical = m_logical;
    trial->m_sharedVerifyProbes = m_sharedVerifyProbes;
    trial->m_symExprCheckBindings = m_symExprCheckBindings;
    trial->m_symWhenCondBindings = m_symWhenCondBindings;
    trial->m_symCallArgBindings = m_symCallArgBindings;
    trial->m_declParamNeedsWitness = m_declParamNeedsWitness;
    trial->m_declParamForceSpecialize = m_declParamForceSpecialize;
    trial->m_typeDeclParamNeedsRuntime = m_typeDeclParamNeedsRuntime;
    HirModule scratch;
    // 共享证明可能早于依赖的逻辑签名解析。隔离绑定也会从签名恢复挂起能力
    scratch.usesSuspend = usesSuspend;
    trial->checkDeclarations(files, scratch);
    if (!scratch.usesSuspend)
        trial->m_defaultDiagnostics.reset();
    auto bound = std::chrono::steady_clock::now();
    // 具体检查本身失败时不授予任何共享许可。
    bool valid = !diag.hasErrors();
    if (compare)
        trial->compareInstances(scratch, m_plan);
    if (!valid)
        m_plan.proven.clear();
    auto compared = std::chrono::steady_clock::now();
    m_templateFacts.clear();
    trial->inspectTemplates(scratch, *this);
    if (trial->m_defaultDiagnostics)
        m_declarationErrors = std::move(*trial->m_defaultDiagnostics).takeItems();
    m_declarationErrors.insert(m_declarationErrors.end(), trial->m_declarationErrors.begin(), trial->m_declarationErrors.end());
    if (m_timings) {
        m_timings->comparisonMs += std::chrono::duration<double, std::milli>(compared - bound).count();
        m_timings->templateMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compared).count();
        m_timings->proofMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
}

AstTypeName TypeChecker::symbolicArgument(TypeId type) const {
    AstTypeName result;
    if (!m_types.isValid(type))
        return result;
    result.isNullable = m_types.isNullable(type);
    auto base = m_types.unwrapNullable(type);
    auto& info = m_types.get(base);
    if (auto p = m_parameters.find(base); p != m_parameters.end())
        result.name = p->second;
    else if (info.kind == TypeKind::Function) {
        result.isSuspend = info.isSuspend;
        result.isFuncType = true;
        result.isReceiverFuncType = info.isReceiverFunc;
        if (info.isReceiverFunc)
            result.receiverType = std::make_shared<AstTypeName>(symbolicArgument(info.funcParamTypes.front()));
        for (size_t i = info.isReceiverFunc ? 1 : 0; i < info.funcParamTypes.size(); ++i)
            result.funcParamTypes.push_back(symbolicArgument(info.funcParamTypes[i]));
        result.funcReturnType = std::make_shared<AstTypeName>(symbolicArgument(info.funcReturnType));
    } else {
        result.name = info.genericBaseName.empty() ? m_types.nameOf(base) : info.genericBaseName;
        for (auto arg : info.genericDisplayArgs)
            result.typeArgs.push_back(symbolicArgument(arg));
    }
    return result;
}

bool TypeChecker::dependsOnParameter(TypeId type) const {
    if (!m_types.isValid(type))
        return false;
    type = m_types.unwrapNullable(type);
    if (m_parameters.contains(type))
        return true;
    auto& info = m_types.get(type);
    auto depends = [&](TypeId t) { return dependsOnParameter(t); };
    return depends(info.elemType) || std::ranges::any_of(info.genericDisplayArgs, depends) || std::ranges::any_of(info.funcParamTypes, depends) || depends(info.funcReturnType);
}
// 在隔离上下文以独立的类型参数占位符检查整个声明。无论是否存在实际调用，都不采用某次特化的结果。
void TypeChecker::inspectTemplates(HirModule& mod, TypeChecker& destination) {
    m_hirMod = &mod;

    std::unordered_set<const AstFuncDecl*> used;
    for (auto* checker : {this, &destination})
        used.insert(checker->m_importGenericFunctions.begin(), checker->m_importGenericFunctions.end());
    auto parameters = [&](const auto& d) {
        std::vector<TypeId> args;
        for (auto& p : d.typeParams) {
            auto id = m_types.reserveClass(p.name, "$parameter" + std::to_string(m_parameters.size()), false, false, false, false, false);
            m_parameters.emplace(id, p.name);
            m_parameterKeys.emplace(id, (std::is_same_v<std::decay_t<decltype(d)>, AstTypeDecl> ? "#owner" : "#function") + std::to_string(args.size()));
            args.push_back(id);
        }
        return args;
    };
    std::unordered_set<const AstFuncDecl*> inspected;
    auto inspect = [&](auto& groups) {
        for (auto& [name, list] : groups)
            for (auto t : list) {
                auto& d = *t.astDecl;
                if (m_inspectingOwner == INVALID_TYPE_ID && t.isDep && !used.contains(&d))
                    continue;
                if (!d.body || (!destination.m_observing && !destination.m_logical && d.visibility != AstVisibility::Public && !t.isPublishedApi && !(m_defaultDiagnostics && needsFunctionInspection(d))))
                    continue;
                inspected.insert(&d);
                m_inspecting = &d;
                m_currentFile = t.sourceFile;
                m_diag.truncate(0);
                auto args = parameters(d);
                std::vector<TypeId> params;
                bool shared = false;
                TypeId result;
                m_collectTemplate = true;
                instantiateGenericFunc(t, 0, args, d.loc, shared, result, params);
                drainPendingGenericInstantiations(mod);
                m_collectTemplate = false;
                m_inspecting = nullptr;
            }
    };
    inspect(m_genericFuncs);
    inspect(m_genericExtFuncs);
    // 非泛型所有者的方法模板同样可能由消费模块实例化。检查期间类型表可增长。
    auto registered = m_typeOrder;
    for (auto id : registered) {
        auto& owner = m_structs.at(id);
        if (!owner.genericMethods.empty() && m_types.get(id).genericBaseName.empty()) {
            auto methods = owner.genericMethods;
            inspect(methods);
        }
    }
    std::unordered_set<const AstTypeDecl*> owners;
    for (auto& [key, decl] : m_importTypes)
        owners.insert(decl);
    for (auto& [key, decl] : destination.m_importTypes)
        owners.insert(decl);
    std::vector<TypeId> equalityOwners;
    for (auto& [name, list] : m_genericTypes)
        for (auto t : list) {
            auto& d = *t.astDecl;
            if (t.isDep ? !owners.contains(&d)
                        : (d.superInterfaces.empty() && !destination.m_observing && !destination.m_logical && d.visibility != AstVisibility::Public && !t.isPublishedApi && !(m_defaultDiagnostics && needsMemberInspection(d))))
                continue;
            m_diag.truncate(0);
            m_currentFile = t.sourceFile;
            m_inspecting = nullptr;
            m_inspectingType = &d;
            m_collectTemplate = true;
            auto id = instantiateGenericType(t.name, parameters(d), d.loc, t.sourceFile);
            m_inspectingType = nullptr;
            m_inspectingOwner = id;
            if (d.kind == AstTypeDeclKind::Interface && !d.superInterfaces.empty() && std::ranges::any_of(d.methods, [](const auto& m) { return m.isExprBody && !m.hasReturnType; }))
                checkInterfaceDefaults(mod);
            drainPendingGenericInstantiations(mod);
            if (auto it = m_structs.find(id); it != m_structs.end()) {
                auto methods = it->second.genericMethods;
                inspect(methods);
            }
            m_collectTemplate = false;
            m_inspectingOwner = INVALID_TYPE_ID;
            // 使用方不生成导入方法体。复用本次隔离检查的规范实例，用定义方同一入口计算相等依赖
            if (t.isDep && d.kind == AstTypeDeclKind::Class && canPreMaterializeSharedGeneric(t) && std::ranges::any_of(d.methods, [](const auto& method) { return method.name == "equals" || method.name == "hashCode"; })) {
                m_diag.truncate(0);
                std::vector<TypeId> args;
                for (const auto& tp : d.typeParams)
                    args.push_back(resolveSharedRefTypeParamBinding(tp.name, d.typeParams, d.whereConstraints, t.sourceFile));
                m_preMaterializingSharedType = true;
                const auto canon = instantiateGenericType(t.name, args, d.loc, t.sourceFile);
                m_preMaterializingSharedType = false;
                drainPendingGenericInstantiations(mod);
                if (m_structs.contains(canon))
                    equalityOwners.push_back(canon);
            }
        }
    for (auto [id, mask] : equalityParamMasks(mod, equalityOwners))
        destination.m_plan.sharedEqualityMasks[m_structs.at(id).astDecl] = mask;
    // 默认值在定义方隔离绑定。只报告无类型依赖的挂起越界，实例和使用依赖仍只来自真实调用
    m_inspecting = nullptr;
    m_collectTemplate = true;
    std::unordered_set<const AstExpr*> defaults;
    for (auto* checker : {this, &destination})
        defaults.insert(checker->m_defaultUses.begin(), checker->m_defaultUses.end());
    for (auto* checker : {this, &destination})
        for (auto& [call, entries] : checker->m_usedDefaults)
            for (auto& [index, expr] : entries)
                defaults.insert(expr);
    const size_t limit = m_funcSigs.size();
    for (size_t i = 0; i < limit; ++i) {
        auto& entry = m_funcSigs[i];
        bool inspectOwn = !entry.isDep && (m_defaultDiagnostics || visibleInPublicInline(entry.visibility, entry.isPublishedApi));
        if (!std::ranges::any_of(entry.paramDefaults, [&](auto p) { return p && (inspectOwn || defaults.contains(p)); }))
            continue;
        if (entry.astDecl && !entry.astDecl->typeParams.empty() && !std::ranges::any_of(entry.typeParamBindings, [&](auto& p) { return m_parameters.contains(p.second); }))
            continue;
        if (m_types.isValid(entry.ownerStructType) && !m_types.get(entry.ownerStructType).genericBaseName.empty() && !dependsOnParameter(entry.ownerStructType))
            continue;
        auto sig = entry;
        m_currentFile = sig.sourceFile;
        auto scope = sig.typeParamBindings;
        if (auto owner = m_structs.find(sig.ownerStructType); owner != m_structs.end())
            scope.insert(owner->second.typeParamBindings.begin(), owner->second.typeParamBindings.end());
        m_typeParamStack.push_back({std::move(scope)});
        for (size_t p = 0; p < sig.paramDefaults.size(); ++p)
            if (auto expr = sig.paramDefaults[p]) {
                m_diag.truncate(0);
                m_dependent = false;
                m_templateFacts.erase(expr);
                checkDefaultExprImpl(*expr, sig.paramTypes.at(p), sig.paramTypes, sig.paramNames, p, sig.paramSymTypes, sig.isSuspend, inlineArgModes(&sig));
                if (!sig.isDep)
                    reportDefaultBoundary(0);
            }
        m_typeParamStack.pop_back();
    }
    // 接口分派的默认值没有被调签名，按接口方法同样绑定；泛型接口只处理占位实例
    std::vector<TypeId> interfaces;
    for (auto& [id, iface] : m_interfaces)
        interfaces.push_back(id);
    for (auto id : interfaces) {
        auto iface = m_interfaces.at(id);
        auto& info = m_types.get(id);
        if (!iface.astDecl || (!info.genericBaseName.empty() && !dependsOnParameter(id)))
            continue;
        bool inspectOwn = !iface.isDep && (m_defaultDiagnostics || visibleInPublicInline(iface.visibility, iface.isPublishedApi));
        m_typeParamStack.push_back(interfaceTypeScope(id));
        m_currentFile = iface.sourceFile;
        for (auto& method : iface.abstractMethods) {
            if (method.declaringInterface != id)
                continue;
            std::vector<TypeId> types{id};
            std::vector<std::string> names{"this"};
            types.insert(types.end(), method.paramTypes.begin(), method.paramTypes.end());
            names.insert(names.end(), method.paramNames.begin(), method.paramNames.end());
            for (size_t p = 0; p < method.paramDefaults.size(); ++p)
                if (auto expr = method.paramDefaults[p]; expr && (inspectOwn || defaults.contains(expr))) {
                    m_diag.truncate(0);
                    m_dependent = false;
                    m_templateFacts.erase(expr);
                    checkDefaultExprImpl(*expr, method.paramTypes.at(p), types, names, p + 1, {}, method.isSuspend);
                    if (!iface.isDep)
                        reportDefaultBoundary(0);
                }
        }
        m_typeParamStack.pop_back();
    }
    // 依赖模块只检查用到的模板体，但待定重载的身份还包含其他候选的签名
    // 同样按声明位置的占位符绑定这些签名，不实例化候选函数，也不记录一次具体调用的类型
    std::vector<const AstFuncDecl*> signatures;
    for (const auto& [expr, fact] : m_templateFacts)
        for (const auto* decl : fact.candidates)
            if (decl && !decl->typeParams.empty() && inspected.insert(decl).second)
                signatures.push_back(decl);
    for (const auto* decl : signatures) {
        const auto& program = destination.semanticIndex();
        auto found = program.index.find(decl);
        if (found == program.index.end())
            continue;
        const auto& fn = program.functions.at(found->second);
        m_currentFile = fn.file;
        m_diag.truncate(0);
        GenericTypeArgScope scope;
        if (fn.owner && !fn.owner->typeParams.empty()) {
            auto owner = parameters(*fn.owner);
            for (size_t i = 0; i < owner.size(); ++i)
                scope.bindings[fn.owner->typeParams[i].name] = owner[i];
        }
        auto args = parameters(*decl);
        for (size_t i = 0; i < args.size(); ++i)
            scope.bindings[decl->typeParams[i].name] = args[i];
        m_typeParamStack.push_back(std::move(scope));
        checkTypeParamConstraints(decl->typeParams, decl->whereConstraints, args, decl->loc, fn.file);
        if (decl->hasReceiver)
            resolveTypeName(decl->receiverType, fn.file);
        for (const auto& param : decl->params)
            resolveTypeName(param.type, fn.file);
        if (decl->hasReturnType)
            resolveTypeName(decl->returnType, fn.file);
        m_typeParamStack.pop_back();
    }
    m_collectTemplate = false;
    destination.m_globalFacts.insert(m_globalFacts.begin(), m_globalFacts.end());
    for (auto& [node, key] : m_typeFacts)
        destination.m_typeFacts[node] = std::move(key);
    for (auto& [call, entries] : m_usedDefaults)
        destination.m_usedDefaults[call] = std::move(entries);
    destination.m_templateFacts = std::move(m_templateFacts);
    m_inspecting = nullptr;
    m_hirMod = nullptr;
}
void TypeChecker::compareInstances(HirModule& mod, SharingPlan& plan) {
    m_hirMod = &mod;
    struct Pair {
        std::string key;
        uint32_t raw, canonical;
        bool equality;
    };
    std::vector<Pair> pairs;
    std::unordered_set<std::string> rejected;
    std::unordered_map<TypeId, TypeId> canonicalOwners;
    std::unordered_map<uint32_t, std::string> funcs;
    std::unordered_map<uint32_t, std::vector<uint64_t>> runtimeArguments;
    std::unordered_map<uint32_t, std::string> members;
    std::unordered_map<TypeId, std::string> types;
    auto erased = [&](auto args, const auto& needs) {
        for (size_t i = 0; i < args.size(); ++i)
            if (m_types.isReference(args[i]) && (i >= needs.size() || !needs[i]))
                args[i] = m_types.anyRefType();
        return args;
    };
    auto failed = [&](size_t n) {
        bool bad = m_diag.items().size() != n;
        m_diag.truncate(n);
        return bad;
    };
    auto role = [&](const FuncSig& sig) {
        if (!m_types.isValid(sig.ownerStructType))
            return sig.name;
        auto prefix = m_types.get(sig.ownerStructType).mangleName + ".";
        return sig.name.starts_with(prefix) ? sig.name.substr(prefix.size()) : sig.name;
    };
    size_t ti = 0, fi = 0;
    // 检查一个规范候选可能再请求另一类实例，两个队列必须共同排空。
    bool pendingExports = true;
    while (ti < m_typeRequests.size() || fi < m_functionRequests.size() || pendingExports) {
        // 先排除真实调用已证明不能物化的规范实例，再为公开实例中的嵌套实参补充同一轮证明
        // 否则仅消费方见到 Cell<Cell<T>> 的具体调用，两端可能选择不同的物理布局
        if (ti == m_typeRequests.size() && fi == m_functionRequests.size()) {
            pendingExports = false;
            m_plan.invalidShared = plan.invalidShared;
            auto n = m_diag.items().size();
            materializeSharedGenericExports(mod);
            if (failed(n))
                break;
        }
        while (ti < m_typeRequests.size()) {
            auto [t, args, id] = m_typeRequests[ti++];
            auto key = instanceKey(t.astDecl, args);
            types[id] = key;
            auto canonical = erased(args, t.paramNeedsRuntimeType);
            if (args == canonical)
                continue;
            m_currentFile = t.sourceFile;
            auto n = m_diag.items().size();
            auto other = instantiateGenericType(t.name, canonical, t.astDecl->loc, t.sourceFile);
            drainPendingGenericInstantiations(mod);
            bool invalid = failed(n) || !m_types.isValid(other);
            if (invalid) {
                rejected.insert(key);
                plan.invalidShared.insert(t.astDecl);
            }
            if (!invalid)
                canonicalOwners[id] = other;
            size_t count = 0;
            for (auto& sig : m_funcSigs) {
                if (sig.ownerStructType != id || (sig.astDecl && !sig.astDecl->typeParams.empty()))
                    continue;
                ++count;
                auto name = role(sig);
                auto it = std::ranges::find_if(m_funcSigs, [&](auto& c) { return c.ownerStructType == other && c.astDecl == sig.astDecl && role(c) == name; });
                if (sig.astDecl && !sig.astDecl->hasReturnType && sig.astDecl->isExprBody && it != m_funcSigs.end() && sig.returnType != it->returnType) {
                    auto pos = std::ranges::find(args, sig.returnType);
                    if (pos != args.end() && canonical[pos - args.begin()] == it->returnType)
                        plan.memberResults[key][sig.astDecl] = pos - args.begin();
                    else
                        rejected.insert(key);
                }
                members[sig.id] = key + "#" + std::to_string(sig.id);
                pairs.push_back({key, sig.id, invalid || it == m_funcSigs.end() ? INVALID_LIR_ID : it->id, sig.astDecl && (sig.astDecl->name == "equals" || sig.astDecl->name == "hashCode")});
            }
            if (!count)
                rejected.insert(key);
        }
        while (fi < m_functionRequests.size()) {
            auto [t, args, id] = m_functionRequests[fi++];
            auto key = instanceKey(t.astDecl, args, t.ownerStructType);
            funcs[id] = key;
            // 试检强制按逻辑实参生成的代码不代表语言要求保留这些运行时类型。
            for (size_t j = 0; j < args.size(); ++j)
                if (j < t.paramNeedsRuntimeType.size() && t.paramNeedsRuntimeType[j])
                    runtimeArguments[id].push_back(m_types.get(args[j]).typeHash);
            auto canonical = erased(args, t.paramNeedsRuntimeType);
            auto owner = t.ownerStructType;
            if (canonicalOwners.contains(owner))
                t.ownerStructType = canonicalOwners.at(owner);
            if (canonical == args && owner == t.ownerStructType)
                continue;
            m_currentFile = t.sourceFile;
            auto n = m_diag.items().size();
            bool sharing = false;
            TypeId result;
            std::vector<TypeId> params;
            auto other = instantiateGenericFunc(t, 0, canonical, t.astDecl->loc, sharing, result, params);
            drainPendingGenericInstantiations(mod);
            if (failed(n) || other >= mod.functions.size()) {
                rejected.insert(key);
                if (types.contains(owner))
                    rejected.insert(types.at(owner));
                pairs.push_back({key, id, INVALID_LIR_ID, false});
                continue;
            }
            if (!t.astDecl->hasReturnType && t.astDecl->isExprBody) {
                auto ret = mod.functions[id].returnType;
                if (ret != result) {
                    auto it = std::ranges::find(args, ret);
                    if (it != args.end() && canonical[it - args.begin()] == result)
                        plan.inferredParameter[key] = it - args.begin();
                    else
                        rejected.insert(key);
                }
            }
            pairs.push_back({key, id, other, false});
        }
    }
    // 遍历真实 HIR 的所有权边（包括闭包适配器）。递归调用只记录引用，不沿调用栈展开。
    // 枚举扩充后必须复核新节点的语义引用边，所有权边由 hirChildren 统一遍历。
    static_assert(static_cast<int>(HirExpr::Kind::UncheckedRefCast) == 79);
    static_assert(static_cast<int>(HirStmt::Kind::Expr) == 9);
    static_assert(static_cast<int>(HirLValueStep::Kind::RawArrayIndex) == 5);
    struct Evidence {
        std::vector<uint64_t> ops;
        // 同一隔离检查内直接比对声明。地址不进入跨模块相等性兼容键。
        std::vector<const AstFuncDecl*> targets;
        std::vector<std::string> deps;
        bool complete = true;
    };
    auto evidence = [&](uint32_t id) {
        Evidence out;
        if (id >= mod.functions.size() || !mod.functions[id].body) {
            out.complete = false;
            return out;
        }
        auto& v = out.ops;
        // 绑定判定目标由其声明位置决定，实参与共享视图的静态 TypeId 可以不同
        auto recordContext = [&](SymTypeId sym, TypeId type) {
            if (!m_types.isReference(type) || !m_symTypes.dependsOnTypeParam(sym) || m_symTypes.containsUnproven(sym))
                return false;
            const auto& fn = m_funcSigs.at(id);
            SymDeclScope scope;
            if (m_types.isValid(fn.ownerStructType))
                scope.push_back({symDeclOfType(fn.ownerStructType), true});
            if (fn.astDecl)
                scope.push_back({symDeclOf(fn.astDecl), false});
            if (!m_symTypes.isClosedOver(sym, scope))
                return false;
            v.push_back(0x43545854ULL);
            v.push_back(TypeTable::computeTypeHash(m_symTypes.format(sym, true, m_types, scope)));
            return true;
        };
        auto reference = [&](uint32_t fid) {
            if (fid == INVALID_LIR_ID)
                return;
            if (fid >= m_funcSigs.size()) {
                out.complete = false;
                return;
            }
            auto& sig = m_funcSigs[fid];
            out.targets.push_back(sig.astDecl);
            std::string binding = sig.ownerModule + "|" + sig.ownerNamespace + "|";
            if (!sig.astDecl)
                binding += role(sig);
            else if (!m_types.isValid(sig.ownerStructType) && sig.astDecl->typeParams.empty())
                binding += computeFuncExportSymbolKey(sig);
            else
                binding += std::to_string(overloadFingerprint(*sig.astDecl));
            if (m_types.isValid(sig.ownerStructType))
                binding += "|" + std::to_string(m_types.get(sig.ownerStructType).typeHash);
            v.push_back(TypeTable::computeTypeHash(binding));
            if (auto args = runtimeArguments.find(fid); args != runtimeArguments.end())
                v.insert(v.end(), args->second.begin(), args->second.end());
            if (funcs.contains(fid))
                out.deps.push_back(funcs.at(fid));
            else if (members.contains(fid))
                out.deps.push_back(members.at(fid));
            else if (types.contains(sig.ownerStructType))
                out.deps.push_back(types.at(sig.ownerStructType));
        };
        walkHir(*mod.functions[id].body, [&](const auto& e) {
            using K = HirExpr::Kind;
            if constexpr (std::is_same_v<std::decay_t<decltype(e)>, HirExpr>) {
                // 与 null 比较时，AnyRef、接口和函数可能保留可空性。该差异会改变后续推断出的实参
                if (m_types.isValid(e.type) && m_symTypes.isNullChecked(e.symType))
                    v.push_back(0x4e554c4cULL + (m_types.isNullable(e.type) ? 1ULL : 0ULL));
                // 静态协议可能直接传播调用者的插件上下文，不能与经 AnyRef 重新取得上下文的分派合并
                if (m_logical) {
                    auto target = mod.protocolTarget(e, m_types);
                    if (target < m_funcSigs.size() && m_logical->hasProvider(m_funcSigs[target].astDecl))
                        reference(target);
                }
                // 引用的动态字符串转换对 String 是恒等操作。
                if (e.kind == K::AnyToString || (e.kind == K::ToString && e.operand && m_types.isReference(e.operand->type)))
                    return true;
                if (e.kind == K::UncheckedRefCast)
                    return true;
                if (e.kind == K::SmartCastRef && e.checkEnumVariantOrdinal < 0 && e.object && m_types.isReference(e.object->type) && m_types.isReference(e.type))
                    return true;
                if (e.kind == K::NullableWrap && e.object && m_types.isReference(e.object->type) && m_types.isReference(e.type))
                    return true;
                if (e.kind > K::UncheckedRefCast || !m_types.isValid(e.type))
                    out.complete = false;
                // B3-5 规定引用的基础方法可通过描述符调用同一个实现。
                auto op = e.kind;
                if (op == K::MethodCall && e.object && m_types.isReference(e.object->type) && e.callArgs.empty() && e.symbolId < m_funcSigs.size()) {
                    auto& method = m_funcSigs[e.symbolId];
                    if (method.isClassMethod && !method.isExtension && !method.isMutating && !method.isSuspend && method.astDecl && (!m_logical || !m_logical->hasProvider(method.astDecl))) {
                        if (method.astDecl->name == "hashCode" && e.type == m_types.intType())
                            op = K::AnyHashCode;
                        if (method.astDecl->name == "toString" && e.type == m_types.stringType())
                            return true;
                    }
                }
                if (op == K::Equals || op == K::HashCode) {
                    const auto* receiver = e.operand ? e.operand.get() : e.lhs ? e.lhs.get() : e.object.get();
                    if (receiver && m_types.isReference(receiver->type))
                        op = op == K::Equals ? K::AnyEquals : K::AnyHashCode;
                }
                v.push_back(static_cast<uint64_t>(op) | (mod.suspends(e, m_types) ? (uint64_t{1} << 63) : 0));
                if (m_types.isValid(e.type) && !m_types.isReference(e.type))
                    v.push_back(m_types.get(e.type).typeHash);
                if (e.kind == K::StructConstruct || e.kind == K::Call || op == K::MethodCall || (e.kind == K::PropGetCall && !e.isVirtualProp)) {
                    reference(e.symbolId);
                    if ((e.kind == K::Call || op == K::MethodCall) && e.genericCall && e.symbolId < m_funcSigs.size()) {
                        if (const auto* calleeDecl = m_funcSigs[e.symbolId].astDecl; calleeDecl && m_declParamNeedsWitness.contains(calleeDecl)) {
                            const auto& calleeWit = m_declParamNeedsWitness.at(calleeDecl);
                            for (size_t r = 0; r < calleeWit.size(); ++r) {
                                if (!calleeWit[r])
                                    continue;
                                if (r < e.genericCall->argBindings.size() && e.genericCall->argBindings[r].callerTypeParamIndex >= 0) {
                                    v.push_back(0x57465744ULL);
                                    v.push_back(static_cast<uint64_t>(e.genericCall->argBindings[r].callerTypeParamIndex));
                                    v.push_back(e.genericCall->argBindings[r].derivedNullable ? 1ULL : 0ULL);
                                } else if (r < e.genericCall->arguments.size()) {
                                    TypeId argT = e.genericCall->arguments[r];
                                    const auto* args = e.bodySubst ? e.bodySubst->find(symDeclOf(calleeDecl)) : nullptr;
                                    if (args && r < args->size() && recordContext(args->at(r), argT))
                                        continue;
                                    TypeId baseT = m_types.unwrapNullable(argT);
                                    v.push_back(0x57434E43ULL);
                                    v.push_back(m_types.get(baseT).typeHash);
                                    v.push_back(m_types.isNullable(argT) ? 1ULL : 0ULL);
                                    v.push_back(TypeTable::computeTypeHash(m_types.nameOf(baseT)));
                                }
                            }
                        }
                    }
                }
                if (e.kind == K::ClassAlloc || e.kind == K::StructConstruct) {
                    if (types.contains(e.type))
                        out.deps.push_back(types.at(e.type));
                    if (m_types.isValid(e.type))
                        v.push_back(m_types.get(e.type).typeHash);
                }
                if (e.kind == K::TypeCheck || e.kind == K::TypeCast) {
                    if (e.witnessTypeParamIndex >= 0 && m_types.isReference(e.castTargetType)) {
                        v.push_back(0x5749544EULL);
                        v.push_back(static_cast<uint64_t>(e.witnessTypeParamIndex));
                        v.push_back(e.witnessSiteNullable ? 1ULL : 0ULL);
                        v.push_back(e.isSafeCast ? 1ULL : 0ULL);
                        v.push_back(e.isNegatedCheck ? 1ULL : 0ULL);
                    } else {
                        if (!recordContext(e.castTargetSym, e.castTargetType))
                            v.push_back(m_types.get(e.castTargetType).typeHash);
                        v.push_back(e.isSafeCast ? 1ULL : 0ULL);
                        v.push_back(e.isNegatedCheck ? 1ULL : 0ULL);
                    }
                }
                if (e.kind == K::When) {
                    v.push_back(e.whenEntries.size());
                    for (const auto& we : e.whenEntries) {
                        v.push_back(we.isElse ? 1ULL : 0ULL);
                        v.push_back(we.conditions.size());
                        for (const auto& wc : we.conditions) {
                            v.push_back(static_cast<uint64_t>(wc.kind));
                            if (wc.kind == HirWhenCondition::Kind::IsType || wc.kind == HirWhenCondition::Kind::NotIsType) {
                                if (wc.witnessTypeParamIndex >= 0 && m_types.isReference(wc.targetType)) {
                                    v.push_back(0x5749544EULL);
                                    v.push_back(static_cast<uint64_t>(wc.witnessTypeParamIndex));
                                    v.push_back(wc.witnessSiteNullable ? 1ULL : 0ULL);
                                } else {
                                    if (!recordContext(wc.targetSym, wc.targetType))
                                        v.push_back(m_types.get(wc.targetType).typeHash);
                                    v.push_back(static_cast<uint64_t>(static_cast<uint32_t>(wc.enumVariantOrdinal)));
                                }
                            }
                        }
                    }
                }
                if (e.kind == K::VirtualCall || e.isVirtualProp) {
                    v.push_back(e.vcallIfaceHash);
                    v.push_back(e.vcallSlotIdx);
                }
                if (e.kind == K::FieldAccess || e.kind == K::ClassFieldAccess)
                    v.push_back(e.fieldIndex);
                if (e.kind == K::GlobalRef) {
                    if (e.symbolId < mod.globals.size())
                        v.push_back(TypeTable::computeTypeHash(mod.globals[e.symbolId].name));
                    else
                        out.complete = false;
                }
                if (e.kind == K::ParamRef || e.kind == K::LocalRef || e.kind == K::CallArgParamRef)
                    v.push_back(e.symbolId);
                v.push_back(e.callArgs.size());
                for (auto& arg : e.callArgs) {
                    v.push_back(arg.paramIndex);
                    v.push_back(arg.defaultSlot.value_or(UINT32_MAX));
                    v.push_back(arg.isMutPtr);
                }
                v.push_back(e.rawIntBits);
                v.push_back(static_cast<uint64_t>(e.binaryOp));
                v.push_back(static_cast<uint64_t>(e.unaryOp));
                v.push_back(e.enumVariantIndex);
            } else if constexpr (std::is_same_v<std::decay_t<decltype(e)>, HirStmt>) {
                if (e.kind > HirStmt::Kind::Expr)
                    out.complete = false;
                v.insert(v.end(),
                         {UINT64_MAX, static_cast<uint64_t>(e.kind), e.operatorIfaceHash, e.operatorSlotIdx, e.forIteratorIfaceHash, e.forIteratorSlotIdx, e.forHasNextIfaceHash, e.forHasNextSlotIdx, e.forNextIfaceHash, e.forNextSlotIdx});
            } else if constexpr (std::is_same_v<std::decay_t<decltype(e)>, HirLValue>) {
                for (auto& step : e.steps) {
                    if (step.kind > HirLValueStep::Kind::RawArrayIndex)
                        out.complete = false;
                    v.insert(v.end(), {static_cast<uint64_t>(step.kind), step.fieldIndex, step.getterIfaceHash, step.vcallIfaceHash, step.getterSlotIdx, step.setterSlotIdx});
                }
            }
            if constexpr (std::is_base_of_v<HirImplicitCaller, std::decay_t<decltype(e)>>)
                visitImplicitCalls(e, mod, m_types, [&](const HirImplicitSite& call) { reference(call.funcId); });
            return true;
        });
        return out;
    };
    // 反向工作队列求最小不动点。相等性只从两个入口按调用顺序遍历有差异的子图。
    std::unordered_map<std::string, std::vector<std::string>> callers, roots;
    std::unordered_map<std::string, Evidence> graph;
    std::unordered_set<std::string> needs;
    std::unordered_map<uint32_t, Evidence> candidates;
    for (auto& pair : pairs) {
        auto raw = evidence(pair.raw);
        auto [slot, fresh] = candidates.try_emplace(pair.canonical);
        if (fresh)
            slot->second = evidence(pair.canonical);
        auto& other = slot->second;
        if (!raw.complete || !other.complete)
            rejected.insert(pair.key);
        auto source = members.contains(pair.raw) ? members.at(pair.raw) : pair.key;
        if (source != pair.key)
            callers[source].push_back(pair.key);
        if (funcs.contains(pair.raw) && types.contains(m_funcSigs[pair.raw].ownerStructType))
            callers[pair.key].push_back(types.at(m_funcSigs[pair.raw].ownerStructType));
        if (pair.equality)
            roots[pair.key].push_back(source);
        if (!raw.complete || !other.complete || raw.targets != other.targets || raw.ops != other.ops)
            needs.insert(source);
        for (auto& dep : raw.deps)
            callers[dep].push_back(source);
        graph.emplace(source, std::move(raw));
    }
    needs.insert(rejected.begin(), rejected.end());
    std::vector<std::string> work(needs.begin(), needs.end());
    for (size_t i = 0; i < work.size(); ++i)
        for (auto& caller : callers[work[i]])
            if (needs.insert(caller).second)
                work.push_back(caller);
    for (auto& pair : pairs)
        if (!needs.contains(pair.key))
            plan.proven.insert(pair.key);
    for (auto& [key, entries] : roots) {
        std::string encoded;
        std::unordered_map<std::string, size_t> visited;
        // 仅用根内首次访问的次序编码回边，不持久化本次检查的编号。
        auto visit = [&](auto& self, const std::string& node) -> void {
            if (!needs.contains(node) || !graph.contains(node))
                return;
            auto [it, first] = visited.try_emplace(node, visited.size());
            if (!first) {
                encoded += "@" + std::to_string(it->second) + ",";
                return;
            }
            auto& facts = graph.at(node);
            encoded += "(";
            for (auto op : facts.ops)
                encoded += std::to_string(op) + ",";
            for (size_t i = 0; i < facts.deps.size(); ++i) {
                auto& dep = facts.deps[i];
                if (needs.contains(dep) && graph.contains(dep)) {
                    encoded += "/" + std::to_string(i);
                    self(self, dep);
                }
            }
            encoded += ")";
        };
        for (auto& root : entries)
            if (needs.contains(root))
                visit(visit, root);
        if (!encoded.empty())
            plan.equality[key] = TypeTable::computeTypeHash(encoded);
    }
    m_hirMod = nullptr;
}
} // namespace yk
