#include "frontend/hir_visit.hpp"
#include "frontend/typechecker.hpp"
#include <chrono>

#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace yk {

namespace {

uint64_t fnv1a64Str(const std::string& s, uint64_t seed = 14695981039346656037ULL) {
    uint64_t h = seed;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t fnv1a64U64(uint64_t v, uint64_t seed) {
    uint64_t h = seed;
    for (int i = 0; i < 8; ++i) {
        h ^= static_cast<uint64_t>((v >> static_cast<unsigned>(i * 8)) & 0xFFu);
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace

const TypeChecker::FileScope* TypeChecker::fileScopeByPath(const std::string& path) const {
    auto it = m_filePathToId.find(path);
    if (it == m_filePathToId.end() || it->second >= m_fileScopes.size()) {
        return nullptr;
    }
    return &m_fileScopes[it->second];
}

const TypeChecker::FileScope* TypeChecker::currentFileScope() const {
    const FileScope* fs = fileScopeByPath(m_currentFile);
    if (fs != nullptr) {
        return fs;
    }
    if (!m_fileScopes.empty()) {
        return &m_fileScopes.back();
    }
    return nullptr;
}

bool TypeChecker::isModuleApiDep(const std::string& modName) const {
    if (modName.empty() || modName == m_moduleName || modName == "std") {
        return true;
    }
    auto it = m_depIsApi.find(modName);
    return it != m_depIsApi.end() && it->second;
}

int TypeChecker::matchSymbolInFileScope(const FileScope* cur, const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, bool isPublishedApi,
                                        const std::string& queryName) const {
    std::string effectiveOwnerMod = ownerModule.empty() ? m_moduleName : ownerModule;
    std::string effectiveOwnerNs = ownerNs.empty() ? effectiveOwnerMod : ownerNs;

    // 1. 可见性过滤
    if (cur != nullptr) {
        if (effectiveOwnerMod == cur->moduleName) {
            if (vis == AstVisibility::Private && ownerFileId != cur->fileId) {
                return 0;
            }
        } else {
            if (vis == AstVisibility::Private) {
                return 0;
            }
            if (vis == AstVisibility::Internal && !(isPublishedApi && (m_state.inPublicInline || m_inGenericInstantiation))) {
                return 0;
            }
        }
    }

    // 2. 匹配名称与命名空间/导入（数值越大优先级越高：4=同文件private/精确import，3=同命名空间，2=显式通配，1=隐式 std.*）
    if (cur == nullptr) {
        return (symName == queryName) ? 3 : 0;
    }

    // 精确 import（含 as 别名）
    auto exIt = cur->exactImports.find(queryName);
    if (exIt != cur->exactImports.end()) {
        if (exIt->second.first == effectiveOwnerNs && exIt->second.second == symName) {
            return 4;
        }
    }

    if (symName != queryName) {
        return 0;
    }

    if (effectiveOwnerMod == cur->moduleName && vis == AstVisibility::Private && ownerFileId == cur->fileId) {
        return 4;
    }

    if (effectiveOwnerNs == cur->namespaceName) {
        return 3;
    }

    for (const auto& wns : cur->wildcardImports) {
        if (wns == effectiveOwnerNs) {
            return 2;
        }
    }

    // 根命名空间 std 自动隐式导入（B5-2）
    if (effectiveOwnerNs == "std") {
        return 1;
    }

    return 0;
}

int TypeChecker::matchSymbolInCurrentFile(const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, bool isPublishedApi, const std::string& queryName) const {
    return matchSymbolInFileScope(currentFileScope(), symName, ownerModule, ownerNs, ownerFileId, vis, isPublishedApi, queryName);
}

const TypeChecker::TypeAliasInfo* TypeChecker::lookupTypeAliasInfo(const std::string& queryName, const std::string& file) const {
    if (queryName.empty()) {
        return nullptr;
    }
    const FileScope* fs = file.empty() ? currentFileScope() : fileScopeByPath(file);
    if (fs == nullptr) {
        fs = currentFileScope();
    }
    const TypeAliasInfo* best = nullptr;
    int bestPrio = 0;
    auto scanKey = [&](const std::string& key) {
        auto it = m_typeAliases.find(key);
        if (it == m_typeAliases.end()) {
            return;
        }
        for (const auto& info : it->second) {
            if (info.decl == nullptr) {
                continue;
            }
            int prio = matchSymbolInFileScope(fs, info.decl->name, info.ownerModule, info.ownerNamespace, info.ownerFileId, info.decl->visibility, info.isPublishedApi, queryName);
            if (prio > bestPrio) {
                bestPrio = prio;
                best = &info;
            }
        }
    };
    scanKey(queryName);
    if (fs != nullptr) {
        auto exIt = fs->exactImports.find(queryName);
        if (exIt != fs->exactImports.end() && exIt->second.second != queryName) {
            scanKey(exIt->second.second);
        }
    }
    return best;
}

TypeChecker::TypeAliasInfo* TypeChecker::lookupTypeAliasInfo(const std::string& queryName, const std::string& file) {
    const auto* cthis = this;
    return const_cast<TypeAliasInfo*>(cthis->lookupTypeAliasInfo(queryName, file));
}

int TypeChecker::matchTypePath(const FileScope* fs, const std::string& path, const std::string& file, const std::string& query) const {
    auto* source = fileScopeByPath(file);
    auto found = m_typePaths.find(file);
    if (!source || found == m_typePaths.end())
        return 0;
    auto root = path.substr(0, path.find('.'));
    auto requested = query.substr(0, query.find('.'));
    int priority = 0;
    for (size_t end = path.find('.');; end = path.find('.', end + 1)) {
        auto it = found->second.find(path.substr(0, end));
        if (it == found->second.end())
            return 0;
        auto& d = *it->second;
        auto published = std::ranges::any_of(d.annotations, [](auto& a) { return a.name == "PublishedApi"; });
        int rank = matchSymbolInFileScope(fs, root, source->moduleName, source->namespaceName, source->fileId, d.visibility, published, requested);
        if (!rank)
            return 0;
        if (!priority)
            priority = rank;
        if (end == std::string::npos)
            return priority;
    }
}

const TypeChecker::GenericTypeTemplate* TypeChecker::lookupGenericTypeTemplate(const std::string& queryName, const std::string& file) const {
    if (queryName.empty()) {
        return nullptr;
    }
    const FileScope* fs = file.empty() ? currentFileScope() : fileScopeByPath(file);
    if (fs == nullptr) {
        fs = currentFileScope();
    }
    // 从当前声明逐级向外查找。成员签名与函数体使用相同的词法路径。
    if (auto owner = m_structs.find(m_state.currentStructType); owner != m_structs.end() && (file.empty() || owner->second.sourceFile == file)) {
        auto& meta = owner->second;
        auto& info = m_types.get(owner->first);
        std::string scope = info.genericBaseName;
        if (scope.empty() && info.mangleName.starts_with(meta.ownerNamespace + "."))
            scope = info.mangleName.substr(meta.ownerNamespace.size() + 1);
        while (!scope.empty()) {
            auto it = m_genericTypes.find(scope + "." + queryName);
            if (it != m_genericTypes.end())
                for (auto& candidate : it->second)
                    if (candidate.sourceFile == meta.sourceFile)
                        return &candidate;
            auto dot = scope.rfind('.');
            if (dot == std::string::npos)
                break;
            scope.resize(dot);
        }
    }
    const GenericTypeTemplate* best = nullptr;
    int bestPrio = 0;
    auto scanKey = [&](const std::string& key) {
        auto it = m_genericTypes.find(key);
        if (it == m_genericTypes.end()) {
            return;
        }
        for (const auto& gt : it->second) {
            if (gt.astDecl == nullptr) {
                continue;
            }
            int prio = gt.name.find('.') != std::string::npos ? matchTypePath(fs, gt.name, gt.sourceFile, queryName)
                                                              : matchSymbolInFileScope(fs, gt.name, gt.ownerModule, gt.ownerNamespace, gt.ownerFileId, gt.astDecl->visibility, gt.isPublishedApi, queryName);
            if (prio > bestPrio) {
                bestPrio = prio;
                best = &gt;
            }
        }
    };
    scanKey(queryName);
    if (fs != nullptr) {
        auto root = queryName.substr(0, queryName.find('.'));
        auto exIt = fs->exactImports.find(root);
        if (exIt != fs->exactImports.end() && exIt->second.second != root) {
            scanKey(exIt->second.second + queryName.substr(root.size()));
        }
    }
    return best;
}

bool TypeChecker::canPreMaterializeSharedGeneric(const GenericTypeTemplate& gt) const {
    if (m_plan.invalidShared.contains(gt.astDecl) || gt.astDecl == nullptr || gt.astDecl->typeParams.empty()) {
        return false;
    }
    for (bool needsRt : gt.paramNeedsRuntimeType) {
        if (needsRt) {
            return false;
        }
    }
    std::unordered_set<std::string> pset;
    for (const auto& tp : gt.astDecl->typeParams) {
        pset.insert(tp.name);
    }
    auto refsTypeParam = [&](auto&& self, const AstTypeName& tn) -> bool {
        if (tn.isFuncType) {
            if (tn.receiverType && self(self, *tn.receiverType)) {
                return true;
            }
            for (const auto& p : tn.funcParamTypes) {
                if (self(self, p)) {
                    return true;
                }
            }
            if (tn.funcReturnType && self(self, *tn.funcReturnType)) {
                return true;
            }
            return false;
        }
        if (tn.typeArgs.empty() && pset.count(tn.name) > 0) {
            return true;
        }
        for (const auto& ta : tn.typeArgs) {
            if (self(self, ta)) {
                return true;
            }
        }
        return false;
    };
    auto checkBound = [&](const AstTypeName& bound) -> bool {
        if (bound.isFuncType || bound.name == "AnyValue") {
            return false;
        }
        if (refsTypeParam(refsTypeParam, bound)) {
            return false;
        }
        if (bound.name == "AnyRef" && bound.typeArgs.empty()) {
            return true;
        }
        if (bound.isNullable) {
            return false;
        }
        if (bound.typeArgs.empty()) {
            TypeId btid = lookupNamedType(bound.name, gt.sourceFile);
            return m_types.isValid(btid) && m_types.get(btid).kind == TypeKind::Interface;
        }
        const auto* bgt = lookupGenericTypeTemplate(bound.name, gt.sourceFile);
        return bgt != nullptr && bgt->astDecl != nullptr && bgt->astDecl->kind == AstTypeDeclKind::Interface;
    };
    for (const auto& tp : gt.astDecl->typeParams) {
        if (tp.hasUpperBound && !checkBound(tp.upperBound)) {
            return false;
        }
    }
    for (const auto& wc : gt.astDecl->whereConstraints) {
        if (!checkBound(wc.bound)) {
            return false;
        }
    }
    return true;
}

void TypeChecker::checkPrivateDepLeak(const std::string& targetOwnerModule, const std::string& symbolName, const SourceLoc& loc, const std::string& file) {
    if (!m_state.forbidPrivateDeps) {
        return;
    }
    if (targetOwnerModule.empty() || targetOwnerModule == m_moduleName || isModuleApiDep(targetOwnerModule)) {
        return;
    }
    std::string ctx = m_state.privateDepContext.empty() ? "public API" : m_state.privateDepContext;
    diagError(file.empty() ? m_currentFile : file, loc, "private dependency module '" + targetOwnerModule + "' symbol '" + symbolName + "' cannot be exposed in " + ctx + " (mark dependency with 'api: true' in yaniko.module.yaml)");
}

void TypeChecker::checkTypePrivateDepLeak(TypeId tid, const SourceLoc& loc, const std::string& file) {
    if (!m_state.forbidPrivateDeps || !m_types.isValid(tid)) {
        return;
    }
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
        checkTypePrivateDepLeak(ti.elemType, loc, file);
        return;
    }
    if (ti.kind == TypeKind::Function) {
        for (TypeId pt : ti.funcParamTypes) {
            checkTypePrivateDepLeak(pt, loc, file);
        }
        checkTypePrivateDepLeak(ti.funcReturnType, loc, file);
        return;
    }
    for (TypeId ga : ti.genericDisplayArgs) {
        checkTypePrivateDepLeak(ga, loc, file);
    }
    auto sit = m_structs.find(tid);
    if (sit != m_structs.end()) {
        checkPrivateDepLeak(sit->second.ownerModule, ti.name, loc, file);
        return;
    }
    auto iit = m_interfaces.find(tid);
    if (iit != m_interfaces.end()) {
        checkPrivateDepLeak(iit->second.ownerModule, ti.name, loc, file);
        return;
    }
}

void TypeChecker::checkSignatureVisibility(TypeId tid, AstVisibility declVis, bool declPublishedApi, const SourceLoc& loc, const std::string& file) {
    if (!m_types.isValid(tid)) {
        return;
    }
    const bool needPublic = (declVis == AstVisibility::Public);
    const bool needApiDep = (declVis == AstVisibility::Public || declPublishedApi);
    if (!needPublic && !needApiDep) {
        return;
    }

    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
        checkSignatureVisibility(ti.elemType, declVis, declPublishedApi, loc, file);
        return;
    }
    if (ti.kind == TypeKind::Function) {
        for (TypeId pt : ti.funcParamTypes) {
            checkSignatureVisibility(pt, declVis, declPublishedApi, loc, file);
        }
        checkSignatureVisibility(ti.funcReturnType, declVis, declPublishedApi, loc, file);
        return;
    }
    for (TypeId ga : ti.genericDisplayArgs) {
        checkSignatureVisibility(ga, declVis, declPublishedApi, loc, file);
    }

    std::string ownerMod;
    AstVisibility targetVis = AstVisibility::Public;
    bool targetPublished = false;
    auto sit = m_structs.find(tid);
    if (sit != m_structs.end()) {
        ownerMod = sit->second.ownerModule;
        targetVis = sit->second.visibility;
        targetPublished = sit->second.isPublishedApi;
    } else {
        auto iit = m_interfaces.find(tid);
        if (iit != m_interfaces.end()) {
            ownerMod = iit->second.ownerModule;
            targetVis = iit->second.visibility;
            targetPublished = iit->second.isPublishedApi;
        } else {
            return;
        }
    }

    if (needPublic && (ownerMod.empty() || ownerMod == m_moduleName)) {
        if (targetVis != AstVisibility::Public && !(declPublishedApi && targetPublished)) {
            diagError(file, loc, "public declaration exposes non-public type '" + ti.name + "'");
        }
    }
    if (needApiDep && !ownerMod.empty() && ownerMod != m_moduleName && !isModuleApiDep(ownerMod)) {
        std::string ctx = declPublishedApi ? "@PublishedApi declaration" : "public signature";
        diagError(file, loc, "private dependency module '" + ownerMod + "' type '" + ti.name + "' cannot be exposed in " + ctx + " (mark dependency with 'api: true' in yaniko.module.yaml)");
    }
}

bool TypeChecker::isPublicHostContractNominalType(TypeId tid) const {
    if (!m_types.isValid(tid)) {
        return false;
    }
    TypeId cur = m_types.canonicalOf(tid);
    while (m_types.isValid(cur)) {
        const TypeInfo& ti = m_types.get(cur);
        if (ti.isLocal || ti.isAnonymous || ti.isBuiltinArray || !ti.genericBaseName.empty()) {
            return false;
        }
        auto sit = m_structs.find(cur);
        if (sit != m_structs.end()) {
            const auto& meta = sit->second;
            if (meta.isSingleton || meta.declKind == AstTypeDeclKind::Object || meta.declKind == AstTypeDeclKind::Companion) {
                return false;
            }
            if (meta.visibility != AstVisibility::Public || (meta.astDecl != nullptr && !meta.astDecl->typeParams.empty())) {
                return false;
            }
            cur = meta.outerTypeId;
            continue;
        }
        auto iit = m_interfaces.find(cur);
        if (iit != m_interfaces.end()) {
            const auto& im = iit->second;
            if (im.visibility != AstVisibility::Public || (im.astDecl != nullptr && !im.astDecl->typeParams.empty())) {
                return false;
            }
            cur = im.outerTypeId;
            continue;
        }
        return false;
    }
    return true;
}

// 运行时可由宿主一侧证明的类型实参：内置标量、非泛型 struct / enum 及其可空形式；引用类型实参在共享实例中被擦除
bool TypeChecker::isRuntimeProvableTypeArg(TypeId tid) const {
    if (!m_types.isValid(tid)) {
        return false;
    }
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind >= TypeKind::Boolean && ti.kind <= TypeKind::Char) {
        return true;
    }
    if (ti.kind == TypeKind::Nullable) {
        return ti.isNullableValue && isRuntimeProvableTypeArg(ti.elemType);
    }
    return (ti.kind == TypeKind::Struct || ti.kind == TypeKind::Enum) && ti.genericBaseName.empty();
}

// D10 流向判定（LANG §9）：可空包装、按值字段与返回值保持流向，函数参数反转流向；宿主流向脚本的泛型实例不得含擦除的类型实参
bool TypeChecker::nativeFlowViolation(TypeId tid, bool hostToScript, int depth, std::unordered_set<uint64_t>& visited, std::string& outReason) const {
    if (!m_types.isValid(tid)) {
        return false;
    }
    // 值类型可通过容器或函数递归引用自身，反向流动时仍须重新检查
    if (!visited.insert((static_cast<uint64_t>(tid) << 1) | static_cast<uint64_t>(hostToScript)).second) {
        return false;
    }
    if (depth > 32) {
        outReason = "type signature is nested too deeply";
        return true;
    }
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray) {
        return nativeFlowViolation(ti.elemType, hostToScript, depth + 1, visited, outReason);
    }
    if (ti.kind == TypeKind::Function) {
        for (TypeId p : ti.funcParamTypes) {
            if (nativeFlowViolation(p, !hostToScript, depth + 1, visited, outReason)) {
                return true;
            }
        }
        return nativeFlowViolation(ti.funcReturnType, hostToScript, depth + 1, visited, outReason);
    }
    if (!ti.genericBaseName.empty()) {
        if (!hostToScript) {
            return false;
        }
        for (TypeId a : ti.genericDisplayArgs) {
            if (!isRuntimeProvableTypeArg(a)) {
                outReason = "'" + m_types.nameOf(tid) + "' would flow from host to script, but its type argument '" + m_types.nameOf(a) + "' is erased at run time; such values can only flow from script to host";
                return true;
            }
            if (nativeFlowViolation(a, true, depth + 1, visited, outReason)) {
                return true;
            }
        }
        return false;
    }
    // 枚举和结构体都按值传递，准入与本次传入的变体无关
    if (ti.kind == TypeKind::Struct || ti.kind == TypeKind::Enum) {
        for (const auto& f : ti.fields) {
            if (nativeFlowViolation(f.type, hostToScript, depth + 1, visited, outReason)) {
                return true;
            }
        }
    }
    return false;
}

void TypeChecker::checkNativeFlowAdmission(TypeId tid, bool hostToScript, const SourceLoc& loc, const std::string& file) {
    std::string reason;
    std::unordered_set<uint64_t> visited;
    if (nativeFlowViolation(tid, hostToScript, 0, visited, reason)) {
        diagError(file, loc, "@Native declaration: " + reason);
    }
}

void TypeChecker::checkNativeTypeVisibility(TypeId tid, const SourceLoc& loc, const std::string& file) {
    if (!m_types.isValid(tid)) {
        return;
    }
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
        checkNativeTypeVisibility(ti.elemType, loc, file);
        return;
    }
    if (ti.kind == TypeKind::Function) {
        for (TypeId pt : ti.funcParamTypes) {
            checkNativeTypeVisibility(pt, loc, file);
        }
        checkNativeTypeVisibility(ti.funcReturnType, loc, file);
        return;
    }
    if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        checkNativeTypeVisibility(m_types.builtinArrayElemType(tid), loc, file);
        return;
    }
    for (TypeId ga : ti.genericDisplayArgs) {
        checkNativeTypeVisibility(ga, loc, file);
    }

    TypeId canon = m_types.canonicalOf(tid);
    bool isCustomNominal = (m_structs.contains(canon) || m_interfaces.contains(canon) || m_annotationClasses.contains(canon));
    if (!isCustomNominal) {
        return;
    }

    TypeId cur = canon;
    while (m_types.isValid(cur)) {
        const TypeInfo& cti = m_types.get(cur);
        if (cti.isLocal || cti.isAnonymous) {
            diagError(file, loc, "@Native signature cannot use local or anonymous type '" + ti.name + "'; custom types in @Native must be declared 'public'");
            return;
        }
        auto sit = m_structs.find(cur);
        if (sit != m_structs.end()) {
            if (sit->second.visibility != AstVisibility::Public) {
                diagError(file, loc, "@Native signature cannot use non-public type '" + ti.name + "'; custom types in @Native must be declared 'public'");
                return;
            }
            if (!sit->second.ownerModule.empty() && sit->second.ownerModule != m_moduleName && !isModuleApiDep(sit->second.ownerModule)) {
                diagError(file, loc, "private dependency module '" + sit->second.ownerModule + "' type '" + ti.name + "' cannot be used in @Native signature");
                return;
            }
            cur = sit->second.outerTypeId;
            continue;
        }
        auto iit = m_interfaces.find(cur);
        if (iit != m_interfaces.end()) {
            if (iit->second.visibility != AstVisibility::Public) {
                diagError(file, loc, "@Native signature cannot use non-public type '" + ti.name + "'; custom types in @Native must be declared 'public'");
                return;
            }
            if (!iit->second.ownerModule.empty() && iit->second.ownerModule != m_moduleName && !isModuleApiDep(iit->second.ownerModule)) {
                diagError(file, loc, "private dependency module '" + iit->second.ownerModule + "' type '" + ti.name + "' cannot be used in @Native signature");
                return;
            }
            cur = iit->second.outerTypeId;
            continue;
        }
        auto ait = m_annotationClasses.find(cur);
        if (ait != m_annotationClasses.end() && ait->second.astDecl != nullptr && ait->second.astDecl->visibility != AstVisibility::Public) {
            diagError(file, loc, "@Native signature cannot use non-public type '" + ti.name + "'; custom types in @Native must be declared 'public'");
            return;
        }
        break;
    }
}

// 扫描本模块中尚未实例化的 public 泛型模板与 @PublishedApi 模板体，拦截对私有依赖符号的直接引用（B5-1 第 3 点）
void TypeChecker::checkGenericTemplatesForPrivateDepLeaks() {
    auto isPrivDepTypeName = [&](const std::string& name, std::string& outDepMod) -> bool {
        if (name.empty()) {
            return false;
        }
        TypeId tid = lookupNamedType(name, m_currentFile);
        if (m_types.isValid(tid)) {
            auto sit = m_structs.find(tid);
            if (sit != m_structs.end() && !sit->second.ownerModule.empty() && sit->second.ownerModule != m_moduleName && !isModuleApiDep(sit->second.ownerModule)) {
                outDepMod = sit->second.ownerModule;
                return true;
            }
            auto iit = m_interfaces.find(tid);
            if (iit != m_interfaces.end() && !iit->second.ownerModule.empty() && iit->second.ownerModule != m_moduleName && !isModuleApiDep(iit->second.ownerModule)) {
                outDepMod = iit->second.ownerModule;
                return true;
            }
        }
        const auto* gt = lookupGenericTypeTemplate(name, m_currentFile);
        if (gt != nullptr && !gt->ownerModule.empty() && gt->ownerModule != m_moduleName && !isModuleApiDep(gt->ownerModule)) {
            outDepMod = gt->ownerModule;
            return true;
        }
        const auto* tai = lookupTypeAliasInfo(name, m_currentFile);
        if (tai != nullptr && !tai->ownerModule.empty() && tai->ownerModule != m_moduleName && !isModuleApiDep(tai->ownerModule)) {
            outDepMod = tai->ownerModule;
            return true;
        }
        return false;
    };

    auto isPrivDepValueName = [&](const std::string& name, std::string& outDepMod) -> bool {
        if (isPrivDepTypeName(name, outDepMod)) {
            return true;
        }
        auto foIt = m_funcOverloads.find(name);
        if (foIt != m_funcOverloads.end()) {
            for (uint32_t fid : foIt->second) {
                const auto& fs = m_funcSigs[fid];
                if (!fs.ownerModule.empty() && fs.ownerModule != m_moduleName && !isModuleApiDep(fs.ownerModule)) {
                    if (matchSymbolInCurrentFile(fs.name, fs.ownerModule, fs.ownerNamespace, fs.ownerFileId, fs.visibility, fs.isPublishedApi, name) > 0) {
                        outDepMod = fs.ownerModule;
                        return true;
                    }
                }
            }
        }
        auto gfIt = m_genericFuncs.find(name);
        if (gfIt != m_genericFuncs.end()) {
            for (const auto& gf : gfIt->second) {
                if (!gf.ownerModule.empty() && gf.ownerModule != m_moduleName && !isModuleApiDep(gf.ownerModule)) {
                    if (matchSymbolInCurrentFile(gf.name, gf.ownerModule, gf.ownerNamespace, gf.ownerFileId, gf.astDecl->visibility, false, name) > 0) {
                        outDepMod = gf.ownerModule;
                        return true;
                    }
                }
            }
        }
        const GlobalInfo* g = lookupGlobal(name);
        if (g != nullptr && !g->ownerModule.empty() && g->ownerModule != m_moduleName && !isModuleApiDep(g->ownerModule)) {
            outDepMod = g->ownerModule;
            return true;
        }
        return false;
    };

    auto scanTypeName = [&](auto&& self, const AstTypeName& tn, const std::string& file, const std::string& ctx) -> void {
        std::string depMod;
        if (isPrivDepTypeName(tn.name, depMod)) {
            diagError(file, tn.loc, "private dependency module '" + depMod + "' symbol '" + tn.name + "' cannot be used in " + ctx + " (mark dependency with 'api: true' in yaniko.module.yaml)");
        }
        for (const auto& ta : tn.typeArgs) {
            self(self, ta, file, ctx);
        }
        if (tn.receiverType) {
            self(self, *tn.receiverType, file, ctx);
        }
        for (const auto& pt : tn.funcParamTypes) {
            self(self, pt, file, ctx);
        }
        if (tn.funcReturnType) {
            self(self, *tn.funcReturnType, file, ctx);
        }
    };

    auto scanExpr = [&](auto&& selfExpr, auto&& selfStmt, const AstExpr* e, const std::string& file, const std::string& ctx) -> void {
        if (e == nullptr) {
            return;
        }
        if (e->kind == AstExpr::Kind::Ident) {
            std::string depMod;
            if (isPrivDepValueName(e->name, depMod)) {
                diagError(file, e->loc, "private dependency module '" + depMod + "' symbol '" + e->name + "' cannot be used in " + ctx + " (mark dependency with 'api: true' in yaniko.module.yaml)");
            }
        }
        for (const auto& ta : e->callTypeArgs) {
            scanTypeName(scanTypeName, ta, file, ctx);
        }
        if (e->kind == AstExpr::Kind::TypeCheck || e->kind == AstExpr::Kind::TypeCast) {
            scanTypeName(scanTypeName, e->targetType, file, ctx);
        }
        selfExpr(selfExpr, selfStmt, e->lhs.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->rhs.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->callee.get(), file, ctx);
        for (const auto& a : e->callArgs) {
            selfExpr(selfExpr, selfStmt, a.value.get(), file, ctx);
        }
        selfExpr(selfExpr, selfStmt, e->trailingLambda.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->cond.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->thenBranch.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->elseBranch.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->whenSubject.get(), file, ctx);
        for (const auto& we : e->whenEntries) {
            for (const auto& wc : we.conditions) {
                selfExpr(selfExpr, selfStmt, wc.expr.get(), file, ctx);
                if (wc.kind == AstWhenCondition::Kind::IsType || wc.kind == AstWhenCondition::Kind::NotIsType) {
                    scanTypeName(scanTypeName, wc.typeAnnot, file, ctx);
                }
            }
            selfExpr(selfExpr, selfStmt, we.body.get(), file, ctx);
        }
        for (const auto& st : e->stmts) {
            selfStmt(selfStmt, selfExpr, st.get(), file, ctx);
        }
        selfExpr(selfExpr, selfStmt, e->tailExpr.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, e->returnValue.get(), file, ctx);
        for (const auto& part : e->templateExprs) {
            selfExpr(selfExpr, selfStmt, part.get(), file, ctx);
        }
        selfExpr(selfExpr, selfStmt, e->lambdaBody.get(), file, ctx);
    };

    auto scanStmt = [&](auto&& selfStmt, auto&& selfExpr, const AstStmt* s, const std::string& file, const std::string& ctx) -> void {
        if (s == nullptr) {
            return;
        }
        if (s->hasTypeAnnot) {
            scanTypeName(scanTypeName, s->typeAnnot, file, ctx);
        }
        selfExpr(selfExpr, selfStmt, s->initExpr.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->delegateExpr.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->target.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->value.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->cond.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->body.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->iterable.get(), file, ctx);
        selfExpr(selfExpr, selfStmt, s->expr.get(), file, ctx);
    };

    auto scanFuncDecl = [&](const AstFuncDecl& f, const std::string& file, const std::string& ctx) {
        std::string savedFile = m_currentFile;
        m_currentFile = file;
        if (f.hasReceiver) {
            scanTypeName(scanTypeName, f.receiverType, file, ctx);
        }
        for (const auto& tp : f.typeParams) {
            if (tp.hasUpperBound) {
                scanTypeName(scanTypeName, tp.upperBound, file, ctx);
            }
        }
        for (const auto& wc : f.whereConstraints) {
            scanTypeName(scanTypeName, wc.bound, file, ctx);
        }
        for (const auto& p : f.params) {
            scanTypeName(scanTypeName, p.type, file, ctx);
            scanExpr(scanExpr, scanStmt, p.defaultValue.get(), file, ctx);
        }
        if (f.hasReturnType) {
            scanTypeName(scanTypeName, f.returnType, file, ctx);
        }
        scanExpr(scanExpr, scanStmt, f.body.get(), file, ctx);
        m_currentFile = savedFile;
    };

    for (const auto& [name, list] : m_genericFuncs) {
        (void)name;
        for (const auto& gf : list) {
            if (gf.isDep || gf.astDecl == nullptr) {
                continue;
            }
            bool pubApi = hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile);
            if (gf.astDecl->visibility == AstVisibility::Public || pubApi) {
                scanFuncDecl(*gf.astDecl, gf.sourceFile, pubApi ? "@PublishedApi generic function" : "public generic function");
            }
        }
    }
    for (const auto& [name, list] : m_genericExtFuncs) {
        (void)name;
        for (const auto& gf : list) {
            if (gf.isDep || gf.astDecl == nullptr) {
                continue;
            }
            bool pubApi = hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile);
            if (gf.astDecl->visibility == AstVisibility::Public || pubApi) {
                scanFuncDecl(*gf.astDecl, gf.sourceFile, pubApi ? "@PublishedApi generic extension" : "public generic extension");
            }
        }
    }
    for (const auto& [tid, smeta] : m_structs) {
        (void)tid;
        if (smeta.isDep || (smeta.visibility != AstVisibility::Public && !smeta.isPublishedApi)) {
            continue;
        }
        for (const auto& [mname, list] : smeta.genericMethods) {
            (void)mname;
            for (const auto& gf : list) {
                if (gf.isDep || gf.astDecl == nullptr) {
                    continue;
                }
                bool pubApi = hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile);
                if (gf.astDecl->visibility == AstVisibility::Public || pubApi) {
                    scanFuncDecl(*gf.astDecl, gf.sourceFile, pubApi ? "@PublishedApi generic method" : "public generic method");
                }
            }
        }
    }
    for (const auto& [name, list] : m_genericTypes) {
        (void)name;
        for (const auto& gt : list) {
            if (gt.isDep || gt.astDecl == nullptr) {
                continue;
            }
            bool pubApi = gt.isPublishedApi;
            if (gt.astDecl->visibility != AstVisibility::Public && !pubApi) {
                continue;
            }
            std::string ctx = pubApi ? "@PublishedApi generic type" : "public generic type";
            std::string savedFile = m_currentFile;
            m_currentFile = gt.sourceFile;
            for (const auto& p : gt.astDecl->primaryParams) {
                scanTypeName(scanTypeName, p.type, gt.sourceFile, ctx);
                scanExpr(scanExpr, scanStmt, p.defaultValue.get(), gt.sourceFile, ctx);
            }
            for (const auto& si : gt.astDecl->superInterfaces) {
                scanTypeName(scanTypeName, si, gt.sourceFile, ctx);
            }
            for (const auto& bf : gt.astDecl->bodyFields) {
                if (bf.hasTypeAnnot) {
                    scanTypeName(scanTypeName, bf.typeAnnot, gt.sourceFile, ctx);
                }
                scanExpr(scanExpr, scanStmt, bf.initExpr.get(), gt.sourceFile, ctx);
                scanExpr(scanExpr, scanStmt, bf.delegateExpr.get(), gt.sourceFile, ctx);
                scanExpr(scanExpr, scanStmt, bf.getter.body.get(), gt.sourceFile, ctx);
                scanExpr(scanExpr, scanStmt, bf.setter.body.get(), gt.sourceFile, ctx);
            }
            for (const auto& ib : gt.astDecl->initBlocks) {
                scanExpr(scanExpr, scanStmt, ib.get(), gt.sourceFile, ctx);
            }
            for (const auto& m : gt.astDecl->methods) {
                scanFuncDecl(m, gt.sourceFile, ctx);
            }
            m_currentFile = savedFile;
        }
    }
}

std::string TypeChecker::canonicalTypeSigString(TypeId tid) const {
    return typeSignature(tid, false);
}

std::string TypeChecker::typeSignature(TypeId tid, bool logical) const {
    auto child = [&](TypeId t) { return typeSignature(t, logical); };
    if (!m_types.isValid(tid)) {
        return "<invalid>";
    }
    TypeId canon = logical ? tid : m_types.canonicalOf(tid);
    const TypeInfo& ti = m_types.get(canon);
    if (logical) {
        if (auto p = m_parameterKeys.find(tid); p != m_parameterKeys.end())
            return p->second;
        if (ti.isLocal || ti.isAnonymous)
            return "local:" + ti.name;
        std::string module;
        auto canonical = m_types.canonicalOf(tid);
        if (auto i = m_structs.find(canonical); i != m_structs.end())
            module = i->second.ownerModule;
        else if (auto j = m_interfaces.find(canonical); j != m_interfaces.end())
            module = j->second.ownerModule;
        auto qualified = module.empty() ? "" : module + "::";
        if (!ti.genericBaseName.empty()) {
            std::string key = qualified + ti.mangleName.substr(0, ti.mangleName.find('$')) + "<";
            for (auto arg : ti.genericDisplayArgs)
                key += child(arg) + ",";
            return key + ">";
        }
        if (!module.empty())
            return qualified + ti.mangleName.substr(0, ti.mangleName.find("$f"));
    }
    switch (ti.kind) {
    case TypeKind::Nullable:
        return child(ti.elemType) + "?";
    case TypeKind::InlineArray:
        return "InlineArray<" + child(ti.elemType) + "," + std::to_string(ti.arrayLen) + ">";
    case TypeKind::Range:
        return "Range<" + child(ti.elemType) + ">";
    case TypeKind::RawArray:
        return "RawArray<" + child(ti.elemType) + ">";
    case TypeKind::Function: {
        std::string s = logical && ti.isReceiverFunc ? "receiver(" : "(";
        for (size_t i = 0; i < ti.funcParamTypes.size(); ++i) {
            if (i > 0) {
                s += ",";
            }
            s += child(ti.funcParamTypes[i]);
        }
        s += ")->" + child(ti.funcReturnType);
        return s;
    }
    default:
        return ti.mangleName.empty() ? ti.name : ti.mangleName;
    }
}

std::string TypeChecker::computeFuncExportSymbolKey(const FuncSig& sig) const {
    if (!sig.exportSymbolKey.empty()) {
        return sig.exportSymbolKey;
    }
    std::string ns = sig.ownerNamespace.empty() ? (sig.ownerModule.empty() ? m_moduleName : sig.ownerModule) : sig.ownerNamespace;
    std::string key;
    if (m_types.isValid(sig.ownerStructType)) {
        key = canonicalTypeSigString(sig.ownerStructType) + "::" + sig.name;
    } else if (sig.isExtension && m_types.isValid(sig.receiverType)) {
        key = ns + "::ext." + canonicalTypeSigString(sig.receiverType) + "." + sig.name;
    } else {
        key = ns + "::" + sig.name;
    }
    key += "(";
    for (size_t i = 0; i < sig.paramTypes.size(); ++i) {
        if (i > 0) {
            key += ",";
        }
        if (i == 0 && sig.isMutating) {
            key += "mut&";
        }
        key += canonicalTypeSigString(sig.paramTypes[i]);
    }
    key += ")->" + canonicalTypeSigString(sig.returnType);
    return key;
}

uint64_t TypeChecker::computeFuncSigHash(const FuncSig& sig) const {
    std::string desc = computeFuncExportSymbolKey(sig);
    desc += "|mut=" + std::to_string(sig.isMutating ? 1 : 0);
    desc += "|nat=" + std::to_string(sig.isNative ? 1 : 0);
    desc += "|ext=" + std::to_string(sig.isExternal ? 1 : 0);
    desc += "|ret=" + canonicalTypeSigString(sig.returnType);
    for (size_t i = 0; i < sig.paramTypes.size(); ++i) {
        desc += "|p=" + canonicalTypeSigString(sig.paramTypes[i]);
        if (sig.isExternal && i < sig.externalParamModes.size()) {
            desc += ":em=" + std::to_string(static_cast<unsigned>(sig.externalParamModes[i]));
        }
    }
    return fnv1a64Str(desc);
}

std::string TypeChecker::logicalTypeContractKey(TypeId tid, bool stripPriv) const {
    return m_types.logicalTypeKey(tid, stripPriv);
}

struct TypeChecker::DeclKeyTrialCtx {
    DiagnosticEngine diag;
    std::unique_ptr<TypeChecker> tc;
    HirModule scratch;
    std::unordered_map<std::string, TypeId> mangleToType;
    std::unordered_map<const AstTypeDecl*, GenericTypeTemplate> genericTemplateByDecl;
    std::unordered_map<std::string, HirModule::GenericDeclLogicalKeys> cache;
    uint32_t nextPlaceholderSeq = 0;

    explicit DeclKeyTrialCtx(const std::string& sourceFile) : diag(sourceFile) {}
};

TypeChecker::TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag) : m_moduleName(std::move(moduleName)), m_sourceFile(std::move(sourceFile)), m_currentFile(m_sourceFile), m_diag(diag) {}

TypeChecker::~TypeChecker() = default;

void TypeChecker::resetDeclKeyTrial() {
    m_declTrial.reset();
}

TypeChecker::DeclKeyTrialCtx* TypeChecker::ensureDeclKeyTrial() const {
    if (m_declKeyTrial || m_contractInputs.empty()) {
        return nullptr;
    }
    if (m_declTrial != nullptr) {
        return m_declTrial.get();
    }
    auto ctx = std::make_unique<DeclKeyTrialCtx>(m_sourceFile);
    ctx->tc = std::make_unique<TypeChecker>(m_moduleName, m_sourceFile, ctx->diag);
    auto& trial = *ctx->tc;
    trial.m_probingShared = true;
    trial.m_proof = true;
    trial.m_templatesOnly = true;
    trial.m_declKeyTrial = true;
    trial.m_suppressImportRecording = true;
    trial.m_logical = m_logical;
    trial.m_sharedVerifyProbes = m_sharedVerifyProbes;
    trial.m_symExprCheckBindings = m_symExprCheckBindings;
    trial.m_symWhenCondBindings = m_symWhenCondBindings;
    trial.m_symCallArgBindings = m_symCallArgBindings;
    trial.m_declParamNeedsWitness = m_declParamNeedsWitness;
    trial.m_declParamForceSpecialize = m_declParamForceSpecialize;
    trial.m_typeDeclParamNeedsRuntime = m_typeDeclParamNeedsRuntime;
    trial.checkDeclarations(m_contractInputs, ctx->scratch);
    trial.m_hirMod = &ctx->scratch;
    for (TypeId tid : trial.m_typeOrder) {
        const TypeInfo& ti = trial.m_types.get(tid);
        if (ti.genericBaseName.empty() && !ti.mangleName.empty()) {
            ctx->mangleToType.emplace(ti.mangleName, tid);
        }
    }
    for (TypeId iid : trial.m_ifaceOrder) {
        const TypeInfo& ti = trial.m_types.get(iid);
        if (ti.genericBaseName.empty() && !ti.mangleName.empty()) {
            ctx->mangleToType.emplace(ti.mangleName, iid);
        }
    }
    for (const auto& [name, list] : trial.m_genericTypes) {
        (void)name;
        for (const auto& gt : list) {
            if (gt.astDecl != nullptr) {
                ctx->genericTemplateByDecl.emplace(gt.astDecl, gt);
            }
        }
    }
    m_declTrial = std::move(ctx);
    return m_declTrial.get();
}

namespace {
TypeId mirrorBuiltinType(const TypeTable& src, TypeTable& dst, TypeId id) {
    if (id == src.intType())
        return dst.intType();
    if (id == src.longType())
        return dst.longType();
    if (id == src.floatType())
        return dst.floatType();
    if (id == src.doubleType())
        return dst.doubleType();
    if (id == src.booleanType())
        return dst.booleanType();
    if (id == src.charType())
        return dst.charType();
    if (id == src.byteType())
        return dst.byteType();
    if (id == src.shortType())
        return dst.shortType();
    if (id == src.ubyteType())
        return dst.ubyteType();
    if (id == src.ushortType())
        return dst.ushortType();
    if (id == src.uintType())
        return dst.uintType();
    if (id == src.ulongType())
        return dst.ulongType();
    if (id == src.nintType())
        return dst.nintType();
    if (id == src.nuintType())
        return dst.nuintType();
    if (id == src.unitType())
        return dst.unitType();
    if (id == src.nothingType())
        return dst.nothingType();
    if (id == src.nullableNothingType())
        return dst.nullableNothingType();
    if (id == src.anyRefType())
        return dst.anyRefType();
    if (id == src.stringType())
        return dst.stringType();
    if (id == src.nativeHandleType())
        return dst.nativeHandleType();
    if (id == src.typeWitnessType())
        return dst.typeWitnessType();
    return INVALID_TYPE_ID;
}
} // namespace

TypeId TypeChecker::mirrorTypeToTrial(DeclKeyTrialCtx& ctx, TypeId srcTid, std::unordered_map<TypeId, TypeId>& backMap, std::unordered_set<TypeId>& visiting) const {
    if (!m_types.isValid(srcTid)) {
        return INVALID_TYPE_ID;
    }
    auto& trial = *ctx.tc;
    if (TypeId bt = mirrorBuiltinType(m_types, trial.m_types, srcTid); trial.m_types.isValid(bt)) {
        return bt;
    }
    const TypeInfo& ti = m_types.get(srcTid);
    if (ti.kind == TypeKind::Nullable) {
        TypeId inner = mirrorTypeToTrial(ctx, ti.elemType, backMap, visiting);
        return trial.m_types.isValid(inner) ? trial.m_types.internNullable(inner) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::InlineArray) {
        TypeId elem = mirrorTypeToTrial(ctx, ti.elemType, backMap, visiting);
        return trial.m_types.isValid(elem) ? trial.m_types.internArray(elem, ti.arrayLen) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::Range) {
        TypeId elem = mirrorTypeToTrial(ctx, ti.elemType, backMap, visiting);
        return trial.m_types.isValid(elem) ? trial.m_types.internRange(elem) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::RawArray) {
        TypeId elem = mirrorTypeToTrial(ctx, ti.elemType, backMap, visiting);
        return trial.m_types.isValid(elem) ? trial.m_types.internRawArray(elem) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::Function) {
        std::vector<TypeId> ps;
        ps.reserve(ti.funcParamTypes.size());
        for (TypeId pt : ti.funcParamTypes) {
            TypeId mp = mirrorTypeToTrial(ctx, pt, backMap, visiting);
            if (!trial.m_types.isValid(mp)) {
                return INVALID_TYPE_ID;
            }
            ps.push_back(mp);
        }
        TypeId ret = mirrorTypeToTrial(ctx, ti.funcReturnType, backMap, visiting);
        if (!trial.m_types.isValid(ret)) {
            return INVALID_TYPE_ID;
        }
        return trial.m_types.internFunction(ps, ret, ti.isReceiverFunc);
    }
    if (!visiting.insert(srcTid).second) {
        return INVALID_TYPE_ID;
    }
    TypeId result = INVALID_TYPE_ID;
    if (!ti.genericBaseName.empty()) {
        const AstTypeDecl* declPtr = nullptr;
        if (auto sit = m_structs.find(m_types.canonicalOf(srcTid)); sit != m_structs.end()) {
            declPtr = sit->second.astDecl;
        } else if (auto iit = m_interfaces.find(m_types.canonicalOf(srcTid)); iit != m_interfaces.end()) {
            declPtr = iit->second.astDecl;
        }
        if (declPtr != nullptr) {
            if (auto tit = ctx.genericTemplateByDecl.find(declPtr); tit != ctx.genericTemplateByDecl.end()) {
                std::vector<TypeId> args;
                args.reserve(ti.genericDisplayArgs.size());
                bool ok = true;
                for (TypeId ga : ti.genericDisplayArgs) {
                    TypeId ma = mirrorTypeToTrial(ctx, ga, backMap, visiting);
                    if (!trial.m_types.isValid(ma)) {
                        ok = false;
                        break;
                    }
                    args.push_back(ma);
                }
                if (ok) {
                    std::string savedFile = trial.m_currentFile;
                    size_t savedErr = ctx.diag.items().size();
                    trial.m_currentFile = tit->second.sourceFile;
                    result = trial.instantiateGenericType(tit->second.name, args, declPtr->loc, tit->second.sourceFile);
                    ctx.diag.truncate(savedErr);
                    trial.m_currentFile = savedFile;
                }
            }
        }
    } else if (auto mit = ctx.mangleToType.find(ti.mangleName); mit != ctx.mangleToType.end()) {
        result = mit->second;
    } else if (ti.isLocal || ti.isAnonymous) {
        // 局部或匿名类型未进入声明试检上下文，使用带接口信息的占位类型并在回映时还原
        TypeId pid = trial.m_types.reserveClass(ti.name, "$decl_local_" + std::to_string(ctx.nextPlaceholderSeq++), false, false, false, false, false);
        std::vector<TypeId> ifaces;
        for (TypeId iid : ti.implementedInterfaces) {
            TypeId mi = mirrorTypeToTrial(ctx, iid, backMap, visiting);
            if (trial.m_types.isValid(mi) && trial.m_types.get(mi).kind == TypeKind::Interface) {
                ifaces.push_back(mi);
            }
        }
        if (!ifaces.empty()) {
            trial.m_types.setTypeInterfaces(pid, std::move(ifaces));
        }
        backMap.emplace(pid, srcTid);
        result = pid;
    }
    visiting.erase(srcTid);
    return result;
}

TypeId TypeChecker::mirrorTypeFromTrial(const DeclKeyTrialCtx& ctx, TypeId trialTid, const std::unordered_map<TypeId, TypeId>& backMap, std::unordered_set<TypeId>& visiting) {
    const auto& trial = *ctx.tc;
    if (!trial.m_types.isValid(trialTid)) {
        return INVALID_TYPE_ID;
    }
    if (auto bit = backMap.find(trialTid); bit != backMap.end()) {
        return bit->second;
    }
    if (TypeId bt = mirrorBuiltinType(trial.m_types, m_types, trialTid); m_types.isValid(bt)) {
        return bt;
    }
    const TypeInfo& ti = trial.m_types.get(trialTid);
    if (ti.kind == TypeKind::Nullable) {
        TypeId inner = mirrorTypeFromTrial(ctx, ti.elemType, backMap, visiting);
        return m_types.isValid(inner) ? m_types.internNullable(inner) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::InlineArray) {
        TypeId elem = mirrorTypeFromTrial(ctx, ti.elemType, backMap, visiting);
        return m_types.isValid(elem) ? m_types.internArray(elem, ti.arrayLen) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::Range) {
        TypeId elem = mirrorTypeFromTrial(ctx, ti.elemType, backMap, visiting);
        return m_types.isValid(elem) ? m_types.internRange(elem) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::RawArray) {
        TypeId elem = mirrorTypeFromTrial(ctx, ti.elemType, backMap, visiting);
        return m_types.isValid(elem) ? m_types.internRawArray(elem) : INVALID_TYPE_ID;
    }
    if (ti.kind == TypeKind::Function) {
        std::vector<TypeId> ps;
        ps.reserve(ti.funcParamTypes.size());
        for (TypeId pt : ti.funcParamTypes) {
            TypeId mp = mirrorTypeFromTrial(ctx, pt, backMap, visiting);
            if (!m_types.isValid(mp)) {
                return INVALID_TYPE_ID;
            }
            ps.push_back(mp);
        }
        TypeId ret = mirrorTypeFromTrial(ctx, ti.funcReturnType, backMap, visiting);
        if (!m_types.isValid(ret)) {
            return INVALID_TYPE_ID;
        }
        return m_types.internFunction(ps, ret, ti.isReceiverFunc);
    }
    if (!visiting.insert(trialTid).second) {
        return INVALID_TYPE_ID;
    }
    TypeId result = INVALID_TYPE_ID;
    if (!ti.genericBaseName.empty()) {
        const AstTypeDecl* declPtr = nullptr;
        std::string declFile;
        if (auto sit = trial.m_structs.find(trial.m_types.canonicalOf(trialTid)); sit != trial.m_structs.end()) {
            declPtr = sit->second.astDecl;
            declFile = sit->second.sourceFile;
        } else if (auto iit = trial.m_interfaces.find(trial.m_types.canonicalOf(trialTid)); iit != trial.m_interfaces.end()) {
            declPtr = iit->second.astDecl;
            declFile = iit->second.sourceFile;
        }
        if (declPtr != nullptr) {
            std::vector<TypeId> args;
            args.reserve(ti.genericDisplayArgs.size());
            bool ok = true;
            for (TypeId ga : ti.genericDisplayArgs) {
                TypeId ma = mirrorTypeFromTrial(ctx, ga, backMap, visiting);
                if (!m_types.isValid(ma)) {
                    ok = false;
                    break;
                }
                args.push_back(ma);
            }
            if (ok) {
                std::string savedFile = m_currentFile;
                m_currentFile = declFile;
                result = instantiateGenericType(ti.genericBaseName, args, declPtr->loc, declFile);
                m_currentFile = savedFile;
            }
        }
    } else {
        for (TypeId tid : m_typeOrder) {
            if (m_types.get(tid).mangleName == ti.mangleName) {
                result = tid;
                break;
            }
        }
        if (!m_types.isValid(result)) {
            for (TypeId iid : m_ifaceOrder) {
                if (m_types.get(iid).mangleName == ti.mangleName) {
                    result = iid;
                    break;
                }
            }
        }
    }
    visiting.erase(trialTid);
    return result;
}

void TypeChecker::inferGenericViewFieldTypes(const AstTypeDecl& decl, const GenericTypeTemplate& tmpl, const std::vector<TypeId>& rawArgs, TypeId viewTid) {
    DeclKeyTrialCtx* ctx = ensureDeclKeyTrial();
    if (ctx == nullptr) {
        return;
    }
    auto tit = ctx->genericTemplateByDecl.find(&decl);
    if (tit == ctx->genericTemplateByDecl.end()) {
        return;
    }
    auto& trial = *ctx->tc;
    std::unordered_map<TypeId, TypeId> backMap;
    std::unordered_set<TypeId> visiting;
    std::vector<TypeId> trialArgs;
    trialArgs.reserve(rawArgs.size());
    for (TypeId arg : rawArgs) {
        TypeId ma = mirrorTypeToTrial(*ctx, arg, backMap, visiting);
        if (!trial.m_types.isValid(ma)) {
            return;
        }
        trialArgs.push_back(ma);
    }
    trial.m_hirMod = &ctx->scratch;
    std::string savedFile = trial.m_currentFile;
    size_t savedErr = ctx->diag.items().size();
    trial.m_currentFile = tit->second.sourceFile;
    TypeId trialTid = trial.instantiateGenericType(tit->second.name, trialArgs, decl.loc, tit->second.sourceFile);
    if (trial.m_types.isValid(trialTid)) {
        GenericTypeArgScope scope;
        for (size_t i = 0; i < decl.typeParams.size() && i < trialArgs.size(); ++i) {
            scope.bindings[decl.typeParams[i].name] = trialArgs[i];
        }
        bool savedInGen = trial.m_inGenericInstantiation;
        trial.m_typeParamStack.push_back(scope);
        trial.m_inGenericInstantiation = true;
        trial.inferOneTypeUntypedProperties(trialTid, ctx->scratch);
        trial.m_inGenericInstantiation = savedInGen;
        trial.m_typeParamStack.pop_back();
    }
    ctx->diag.truncate(savedErr);
    trial.m_currentFile = savedFile;
    auto sit = trial.m_structs.find(trialTid);
    if (sit == trial.m_structs.end()) {
        return;
    }
    // 先收集所有回映后的类型，避免 instantiateGenericType 修改 m_structs 造成引用失效
    std::vector<std::pair<std::string, TypeId>> inferredFields;
    for (const auto& bf : decl.bodyFields) {
        if (bf.hasTypeAnnot || bf.initExpr == nullptr) {
            continue;
        }
        auto pit = sit->second.props.find(bf.name);
        if (pit == sit->second.props.end() || !trial.m_types.isValid(pit->second.type)) {
            continue;
        }
        std::unordered_set<TypeId> backVisiting;
        TypeId mapped = mirrorTypeFromTrial(*ctx, pit->second.type, backMap, backVisiting);
        if (m_types.isValid(mapped)) {
            inferredFields.emplace_back(bf.name, mapped);
        }
    }
    auto vit = m_structs.find(viewTid);
    if (vit != m_structs.end()) {
        for (auto& [fname, ftype] : inferredFields) {
            vit->second.logicalFieldTypes[fname] = ftype;
        }
    }
    (void)tmpl;
}

HirModule::GenericDeclLogicalKeys TypeChecker::buildGenericDeclLogicalKeys(TypeId canon) const {
    HirModule::GenericDeclLogicalKeys out;
    if (!m_types.isValid(canon)) {
        out.complete = false;
        return out;
    }
    const TypeInfo& ti = m_types.get(canon);
    if (ti.genericBaseName.empty()) {
        return out;
    }
    const AstTypeDecl* declPtr = nullptr;
    if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
        declPtr = sit->second.astDecl;
    } else if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
        declPtr = iit->second.astDecl;
    }
    if (declPtr == nullptr) {
        out.complete = false;
        return out;
    }
    const AstTypeDecl& decl = *declPtr;
    const auto& erased = !ti.genericIdentityErased.empty() ? ti.genericIdentityErased : ti.genericArgIsShared;
    bool anyErased = false;
    for (size_t i = 0; i < erased.size(); ++i) {
        if (erased[i]) {
            anyErased = true;
            break;
        }
    }

    // 泛型实例中非擦除实参自身可能内嵌被擦除的引用实参，声明身份须将其内部擦除槽归一为 #erased
    auto formatConcreteType = [&](auto&& self, const TypeTable& tt, TypeId tid, bool maskInnerErased, std::unordered_set<TypeId>& visiting) -> std::string {
        if (!tt.isValid(tid)) {
            out.complete = false;
            return "#invalid:" + std::to_string(tid);
        }
        const TypeInfo& tinfo = tt.get(tid);
        switch (tinfo.kind) {
        case TypeKind::Nullable:
            return self(self, tt, tinfo.elemType, maskInnerErased, visiting) + "?";
        case TypeKind::InlineArray:
            return "InlineArray<" + self(self, tt, tinfo.elemType, maskInnerErased, visiting) + "," + std::to_string(tinfo.arrayLen) + ">";
        case TypeKind::Range:
            return "Range<" + self(self, tt, tinfo.elemType, maskInnerErased, visiting) + ">";
        case TypeKind::RawArray:
            return "RawArray<" + self(self, tt, tinfo.elemType, maskInnerErased, visiting) + ">";
        case TypeKind::Function: {
            std::string s = tinfo.isReceiverFunc ? "recv(" : "(";
            for (size_t i = 0; i < tinfo.funcParamTypes.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += self(self, tt, tinfo.funcParamTypes[i], maskInnerErased, visiting);
            }
            s += ")->" + self(self, tt, tinfo.funcReturnType, maskInnerErased, visiting);
            return "(" + s + ")";
        }
        default:
            break;
        }
        if (tinfo.kind == TypeKind::Class && tinfo.isBuiltinArray) {
            return "std.Array<" + self(self, tt, tt.builtinArrayElemType(tid), maskInnerErased, visiting) + ">";
        }
        if (!tinfo.genericBaseName.empty()) {
            if (!visiting.insert(tid).second) {
                return "#cycle:" + std::to_string(tid);
            }
            std::string base = !tinfo.genericDeclMangle.empty() ? tinfo.genericDeclMangle : (!tinfo.mangleName.empty() ? tinfo.mangleName.substr(0, tinfo.mangleName.find('$')) : tinfo.genericBaseName);
            base = TypeTable::stripPrivateFileTag(base);
            const auto& argErased = !tinfo.genericIdentityErased.empty() ? tinfo.genericIdentityErased : tinfo.genericArgIsShared;
            std::string s = base + "<";
            for (size_t i = 0; i < tinfo.genericDisplayArgs.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                if (maskInnerErased && i < argErased.size() && argErased[i]) {
                    s += "#erased";
                } else {
                    s += self(self, tt, tinfo.genericDisplayArgs[i], maskInnerErased, visiting);
                }
            }
            s += ">";
            visiting.erase(tid);
            return s;
        }
        std::string raw = tinfo.mangleName.empty() ? tinfo.name : tinfo.mangleName;
        return TypeTable::stripPrivateFileTag(raw);
    };

    // 无任何被擦除槽位的全特化泛型实例：直接从已解析的 canon TypeId 提取，无需隔离试检
    if (!anyErased) {
        std::unordered_set<TypeId> vis;
        for (TypeId iid : ti.implementedInterfaces) {
            vis.clear();
            out.implementedIfaceKeys.push_back(formatConcreteType(formatConcreteType, m_types, iid, true, vis));
        }
        std::sort(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end());
        out.implementedIfaceKeys.erase(std::unique(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end()), out.implementedIfaceKeys.end());
        for (const auto& sf : ti.subFields) {
            vis.clear();
            out.subFieldKeys.push_back(formatConcreteType(formatConcreteType, m_types, sf.type, true, vis));
        }
        if (ti.kind == TypeKind::Class || ti.kind == TypeKind::Struct) {
            for (const auto& f : ti.fields) {
                vis.clear();
                out.fieldKeys.push_back(formatConcreteType(formatConcreteType, m_types, f.type, true, vis));
            }
        } else if (ti.kind == TypeKind::Enum) {
            out.enumVariantFieldKeys.resize(ti.enumVariants.size());
            for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
                for (const auto& ef : ti.enumVariants[vi].fields) {
                    vis.clear();
                    out.enumVariantFieldKeys[vi].push_back(formatConcreteType(formatConcreteType, m_types, ef.type, true, vis));
                }
            }
        } else if (ti.kind == TypeKind::Interface) {
            out.superIfaceKeys = out.implementedIfaceKeys;
            if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
                const auto& im = iit->second;
                out.ifaceSlotParamKeys.resize(im.slots.size());
                out.ifaceSlotRetKeys.resize(im.slots.size());
                for (size_t si = 0; si < im.slots.size(); ++si) {
                    for (TypeId pt : im.slots[si].paramTypes) {
                        vis.clear();
                        out.ifaceSlotParamKeys[si].push_back(formatConcreteType(formatConcreteType, m_types, pt, true, vis));
                    }
                    vis.clear();
                    out.ifaceSlotRetKeys[si] = formatConcreteType(formatConcreteType, m_types, im.slots[si].returnType, true, vis);
                }
            }
        }
        return out;
    }

    // 含被擦除槽位：复用隔离试检 TypeChecker，为被擦除参数绑定占位类型 $decl_tp_<i>，由原类型检查器完成别名展开与推断
    DeclKeyTrialCtx* ctx = ensureDeclKeyTrial();
    if (ctx == nullptr) {
        out.complete = false;
        return out;
    }
    auto tit = ctx->genericTemplateByDecl.find(declPtr);
    if (tit == ctx->genericTemplateByDecl.end()) {
        out.complete = false;
        return out;
    }
    auto& trial = *ctx->tc;
    std::string cacheKey = std::to_string(reinterpret_cast<uintptr_t>(declPtr)) + "|";
    for (size_t i = 0; i < decl.typeParams.size(); ++i) {
        bool isErased = (i < erased.size() && erased[i]);
        if (i > 0) {
            cacheKey += ",";
        }
        if (isErased) {
            cacheKey += "#p" + std::to_string(i);
        } else if (i < ti.genericDisplayArgs.size()) {
            std::unordered_set<TypeId> vis;
            cacheKey += formatConcreteType(formatConcreteType, m_types, ti.genericDisplayArgs[i], true, vis);
        }
    }
    if (auto cit = ctx->cache.find(cacheKey); cit != ctx->cache.end()) {
        out = cit->second;
        // 拆分实例还需与具体 canon 实例核对推断字段是否依赖具体擦除实参
        if (ti.kind == TypeKind::Class || ti.kind == TypeKind::Struct) {
            const char* idPrefix = ti.kind == TypeKind::Struct ? "struct:" : "class:";
            bool ownIdentity = ti.typeHash == TypeTable::computeTypeHash(idPrefix + ti.mangleName);
            if (!ownIdentity) {
                std::vector<std::string> concreteArgKeys;
                concreteArgKeys.reserve(ti.genericDisplayArgs.size());
                for (TypeId ga : ti.genericDisplayArgs) {
                    concreteArgKeys.push_back(logicalTypeContractKey(ga, true));
                }
                auto substParams = [&](const std::string& s) {
                    std::string r;
                    r.reserve(s.size());
                    for (size_t pos = 0; pos < s.size();) {
                        if (s.compare(pos, 7, "#param:") == 0) {
                            size_t end = pos + 7;
                            size_t idx = 0;
                            while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) {
                                idx = idx * 10u + static_cast<size_t>(s[end] - '0');
                                ++end;
                            }
                            if (end > pos + 7 && idx < concreteArgKeys.size()) {
                                r += concreteArgKeys[idx];
                                pos = end;
                                continue;
                            }
                        }
                        r.push_back(s[pos++]);
                    }
                    return r;
                };
                for (size_t fi = 0; fi < ti.fields.size() && fi < out.fieldKeys.size(); ++fi) {
                    if (out.fieldKeys[fi].rfind("#inst-dep:", 0) == 0) {
                        out.needsInstanceRepKey = true;
                        continue;
                    }
                    std::string concreteFieldKey = logicalTypeContractKey(ti.fields[fi].type, true);
                    if (substParams(out.fieldKeys[fi]) != concreteFieldKey) {
                        out.fieldKeys[fi] = "#inst-dep:" + ti.fields[fi].name;
                        out.needsInstanceRepKey = true;
                    }
                }
            }
        }
        return out;
    }

    std::unordered_map<TypeId, size_t> placeholderIndex;
    std::unordered_map<TypeId, TypeId> backMap;
    std::vector<TypeId> trialArgs;
    trialArgs.reserve(decl.typeParams.size());
    GenericTypeArgScope tempScope;
    std::vector<size_t> boundedPlaceholderSlots;

    auto isTrivialBound = [](const AstTypeName& tn) { return (tn.name == "AnyRef" || tn.name == "AnyValue") && tn.typeArgs.empty() && !tn.isFuncType; };
    auto hasNonTrivialBound = [&](const AstTypeParam& tp) {
        if (tp.hasUpperBound && !isTrivialBound(tp.upperBound)) {
            return true;
        }
        for (const auto& wc : decl.whereConstraints) {
            if (wc.paramName == tp.name && !isTrivialBound(wc.bound)) {
                return true;
            }
        }
        return false;
    };

    for (size_t i = 0; i < decl.typeParams.size(); ++i) {
        const auto& tp = decl.typeParams[i];
        bool isErased = (i < erased.size() && erased[i]);
        if (isErased) {
            std::string pMangle = "$decl_tp_" + std::to_string(ctx->nextPlaceholderSeq++);
            TypeId pid = INVALID_TYPE_ID;
            if (hasNonTrivialBound(tp)) {
                pid = trial.m_types.reserveInterface(tp.name, pMangle, false, false, false);
                InterfaceMeta pim;
                pim.typeId = pid;
                pim.ownerModule = tit->second.ownerModule;
                pim.ownerNamespace = tit->second.ownerNamespace;
                pim.sourceFile = tit->second.sourceFile;
                trial.m_interfaces.emplace(pid, std::move(pim));
                boundedPlaceholderSlots.push_back(i);
            } else {
                pid = trial.m_types.reserveClass(tp.name, pMangle, false, false, false, false, false);
            }
            trial.m_parameters.emplace(pid, tp.name);
            placeholderIndex.emplace(pid, i);
            tempScope.bindings[tp.name] = pid;
            trialArgs.push_back(pid);
        } else if (i < ti.genericDisplayArgs.size()) {
            std::unordered_set<TypeId> vis;
            TypeId ma = mirrorTypeToTrial(*ctx, ti.genericDisplayArgs[i], backMap, vis);
            if (!trial.m_types.isValid(ma)) {
                out.complete = false;
                return out;
            }
            tempScope.bindings[tp.name] = ma;
            trialArgs.push_back(ma);
        }
    }

    trial.m_hirMod = &ctx->scratch;
    std::string savedFile = trial.m_currentFile;
    trial.m_currentFile = tit->second.sourceFile;
    size_t savedDiag = ctx->diag.items().size();

    if (!boundedPlaceholderSlots.empty()) {
        trial.m_typeParamStack.push_back(tempScope);
        for (size_t slot : boundedPlaceholderSlots) {
            TypeId pid = trialArgs[slot];
            const auto& tp = decl.typeParams[slot];
            size_t savedBoundErr = ctx->diag.items().size();
            TypeId boundTid = trial.resolveSharedRefTypeParamBinding(tp.name, decl.typeParams, decl.whereConstraints, tit->second.sourceFile);
            ctx->diag.truncate(savedBoundErr);
            if (trial.m_types.isValid(boundTid) && trial.m_types.get(boundTid).kind == TypeKind::Interface) {
                auto bit = trial.m_interfaces.find(boundTid);
                if (bit != trial.m_interfaces.end()) {
                    InterfaceMeta pim = bit->second;
                    pim.typeId = pid;
                    auto addUniq = [](std::vector<TypeId>& vec, TypeId id) {
                        if (std::find(vec.begin(), vec.end(), id) == vec.end()) {
                            vec.push_back(id);
                        }
                    };
                    if (!trial.m_types.get(boundTid).isIntersectionBound) {
                        addUniq(pim.directSupers, boundTid);
                        addUniq(pim.allSupers, boundTid);
                    }
                    trial.m_types.setTypeInterfaces(pid, pim.allSupers);
                    trial.m_interfaces[pid] = std::move(pim);
                }
            }
        }
        trial.m_typeParamStack.pop_back();
    }

    TypeId trialTid = trial.instantiateGenericType(tit->second.name, trialArgs, decl.loc, tit->second.sourceFile);
    bool inferOk = trial.m_types.isValid(trialTid);
    if (inferOk && decl.kind != AstTypeDeclKind::Interface) {
        size_t beforeInferErr = ctx->diag.items().size();
        bool savedInGen = trial.m_inGenericInstantiation;
        trial.m_typeParamStack.push_back(tempScope);
        trial.m_inGenericInstantiation = true;
        trial.inferOneTypeUntypedProperties(trialTid, ctx->scratch);
        trial.m_inGenericInstantiation = savedInGen;
        trial.m_typeParamStack.pop_back();
        if (ctx->diag.items().size() != beforeInferErr) {
            inferOk = false;
        }
    }
    ctx->diag.truncate(savedDiag);
    trial.m_currentFile = savedFile;

    if (!trial.m_types.isValid(trialTid)) {
        out.complete = false;
        return out;
    }

    std::function<std::string(TypeId, std::unordered_set<TypeId>&, bool&)> formatTrialType;
    formatTrialType = [&](TypeId tid, std::unordered_set<TypeId>& visiting, bool& valid) -> std::string {
        if (!trial.m_types.isValid(tid)) {
            valid = false;
            return "#invalid:" + std::to_string(tid);
        }
        if (auto pit = placeholderIndex.find(tid); pit != placeholderIndex.end()) {
            return "#param:" + std::to_string(pit->second);
        }
        const TypeInfo& tinfo = trial.m_types.get(tid);
        switch (tinfo.kind) {
        case TypeKind::Nullable:
            return formatTrialType(tinfo.elemType, visiting, valid) + "?";
        case TypeKind::InlineArray:
            return "InlineArray<" + formatTrialType(tinfo.elemType, visiting, valid) + "," + std::to_string(tinfo.arrayLen) + ">";
        case TypeKind::Range:
            return "Range<" + formatTrialType(tinfo.elemType, visiting, valid) + ">";
        case TypeKind::RawArray:
            return "RawArray<" + formatTrialType(tinfo.elemType, visiting, valid) + ">";
        case TypeKind::Function: {
            std::string s = tinfo.isReceiverFunc ? "recv(" : "(";
            for (size_t i = 0; i < tinfo.funcParamTypes.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += formatTrialType(tinfo.funcParamTypes[i], visiting, valid);
            }
            s += ")->" + formatTrialType(tinfo.funcReturnType, visiting, valid);
            return "(" + s + ")";
        }
        default:
            break;
        }
        if (tinfo.kind == TypeKind::Class && tinfo.isBuiltinArray) {
            return "std.Array<" + formatTrialType(trial.m_types.builtinArrayElemType(tid), visiting, valid) + ">";
        }
        if (!tinfo.genericBaseName.empty()) {
            if (!visiting.insert(tid).second) {
                return "#cycle:" + std::to_string(tid);
            }
            std::string base = !tinfo.genericDeclMangle.empty() ? tinfo.genericDeclMangle : (!tinfo.mangleName.empty() ? tinfo.mangleName.substr(0, tinfo.mangleName.find('$')) : tinfo.genericBaseName);
            base = TypeTable::stripPrivateFileTag(base);
            std::string s = base + "<";
            for (size_t i = 0; i < tinfo.genericDisplayArgs.size(); ++i) {
                if (i > 0) {
                    s += ",";
                }
                s += formatTrialType(tinfo.genericDisplayArgs[i], visiting, valid);
            }
            s += ">";
            visiting.erase(tid);
            return s;
        }
        std::string raw = tinfo.mangleName.empty() ? tinfo.name : tinfo.mangleName;
        return TypeTable::stripPrivateFileTag(raw);
    };

    const TypeInfo& trialTi = trial.m_types.get(trialTid);
    std::unordered_set<TypeId> vis;
    bool dummyValid = true;
    for (TypeId iid : trialTi.implementedInterfaces) {
        vis.clear();
        dummyValid = true;
        std::string ik = formatTrialType(iid, vis, dummyValid);
        if (!dummyValid) {
            out.complete = false;
        }
        out.implementedIfaceKeys.push_back(std::move(ik));
    }
    std::sort(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end());
    out.implementedIfaceKeys.erase(std::unique(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end()), out.implementedIfaceKeys.end());

    out.subFieldKeys.reserve(trialTi.subFields.size());
    for (const auto& sf : trialTi.subFields) {
        vis.clear();
        bool v = true;
        out.subFieldKeys.push_back(formatTrialType(sf.type, vis, v));
        if (!v) {
            out.complete = false;
        }
    }

    if (ti.kind == TypeKind::Class || ti.kind == TypeKind::Struct) {
        const char* idPrefix = ti.kind == TypeKind::Struct ? "struct:" : "class:";
        bool ownIdentity = ti.typeHash == TypeTable::computeTypeHash(idPrefix + ti.mangleName);
        std::vector<std::string> concreteArgKeys;
        concreteArgKeys.reserve(ti.genericDisplayArgs.size());
        for (TypeId ga : ti.genericDisplayArgs) {
            concreteArgKeys.push_back(logicalTypeContractKey(ga, true));
        }
        auto substParams = [&](const std::string& s) {
            std::string r;
            r.reserve(s.size());
            for (size_t pos = 0; pos < s.size();) {
                if (s.compare(pos, 7, "#param:") == 0) {
                    size_t end = pos + 7;
                    size_t idx = 0;
                    while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) {
                        idx = idx * 10u + static_cast<size_t>(s[end] - '0');
                        ++end;
                    }
                    if (end > pos + 7 && idx < concreteArgKeys.size()) {
                        r += concreteArgKeys[idx];
                        pos = end;
                        continue;
                    }
                }
                r.push_back(s[pos++]);
            }
            return r;
        };
        out.fieldKeys.reserve(ti.fields.size());
        for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
            const auto& f = ti.fields[fi];
            const StructFieldInfo* tfPtr = (fi < trialTi.fields.size() && trialTi.fields[fi].name == f.name) ? &trialTi.fields[fi] : nullptr;
            if (tfPtr == nullptr) {
                for (const auto& cand : trialTi.fields) {
                    if (cand.name == f.name) {
                        tfPtr = &cand;
                        break;
                    }
                }
            }
            bool v = (tfPtr != nullptr);
            vis.clear();
            std::string tk = (tfPtr != nullptr) ? formatTrialType(tfPtr->type, vis, v) : std::string{};
            if (!v) {
                // 占位试检无法确定而具体实例类型合法（如重载依赖具体实参），标记为实例级表示依赖
                if (!ownIdentity && m_types.isValid(f.type)) {
                    out.fieldKeys.push_back("#inst-dep:" + f.name);
                    out.needsInstanceRepKey = true;
                } else {
                    out.complete = false;
                    out.fieldKeys.push_back("#invalid:" + f.name);
                }
                continue;
            }
            if (!ownIdentity && m_types.isValid(f.type)) {
                std::string concreteFieldKey = logicalTypeContractKey(f.type, true);
                if (substParams(tk) != concreteFieldKey) {
                    out.fieldKeys.push_back("#inst-dep:" + f.name);
                    out.needsInstanceRepKey = true;
                    continue;
                }
            }
            out.fieldKeys.push_back(std::move(tk));
        }
    } else if (ti.kind == TypeKind::Enum) {
        out.enumVariantFieldKeys.resize(trialTi.enumVariants.size());
        for (size_t vi = 0; vi < trialTi.enumVariants.size(); ++vi) {
            for (const auto& ef : trialTi.enumVariants[vi].fields) {
                vis.clear();
                bool v = true;
                out.enumVariantFieldKeys[vi].push_back(formatTrialType(ef.type, vis, v));
                if (!v) {
                    out.complete = false;
                }
            }
        }
    } else if (ti.kind == TypeKind::Interface) {
        out.superIfaceKeys = out.implementedIfaceKeys;
        if (auto iit = trial.m_interfaces.find(trialTid); iit != trial.m_interfaces.end()) {
            const auto& im = iit->second;
            out.ifaceSlotParamKeys.resize(im.slots.size());
            out.ifaceSlotRetKeys.resize(im.slots.size());
            for (size_t si = 0; si < im.slots.size(); ++si) {
                for (TypeId pt : im.slots[si].paramTypes) {
                    vis.clear();
                    bool v = true;
                    out.ifaceSlotParamKeys[si].push_back(formatTrialType(pt, vis, v));
                    if (!v) {
                        out.complete = false;
                    }
                }
                vis.clear();
                bool v = true;
                out.ifaceSlotRetKeys[si] = formatTrialType(im.slots[si].returnType, vis, v);
                if (!v) {
                    out.complete = false;
                }
            }
        }
    }
    if (inferOk || out.needsInstanceRepKey) {
        ctx->cache.emplace(cacheKey, out);
    }
    return out;
}

uint64_t TypeChecker::computeTypeLayoutHashImpl(TypeId tid, std::unordered_set<TypeId>& visited) const {
    if (!m_types.isValid(tid)) {
        return 0;
    }
    TypeId canon = m_types.canonicalOf(tid);
    const TypeInfo& ti = m_types.get(canon);
    HirModule::GenericDeclLogicalKeys gdk;
    const bool hasGdk = (canon == tid && !ti.genericBaseName.empty());
    if (hasGdk) {
        gdk = buildGenericDeclLogicalKeys(canon);
    }
    if (m_declKeyTrial) {
        return 0;
    }
    uint64_t h = fnv1a64Str("layout:" + ti.mangleName);
    h = fnv1a64U64(static_cast<uint64_t>(ti.kind), h);
    h = fnv1a64U64(ti.size, h);
    h = fnv1a64U64(ti.align, h);
    h = fnv1a64U64(ti.heapSize, h);
    h = fnv1a64U64(ti.heapAlign, h);
    h = fnv1a64U64(ti.explicitAlign, h);
    h = fnv1a64U64(ti.hasRefs ? 1ULL : 0ULL, h);
    h = fnv1a64U64(ti.hasConditionalRefs ? 1ULL : 0ULL, h);
    h = fnv1a64U64(ti.refOffsets.size(), h);
    for (uint32_t ro : ti.refOffsets) {
        h = fnv1a64U64(ro, h);
    }
    h = fnv1a64U64(ti.heapRefOffsets.size(), h);
    for (uint32_t hro : ti.heapRefOffsets) {
        h = fnv1a64U64(hro, h);
    }
    if (!visited.insert(tid).second) {
        return h;
    }
    auto isValueComposite = [&](TypeId ft) -> bool {
        if (!m_types.isValid(ft)) {
            return false;
        }
        const TypeInfo& fti = m_types.get(m_types.canonicalOf(ft));
        return fti.kind == TypeKind::Struct || fti.kind == TypeKind::Enum || fti.kind == TypeKind::InlineArray || (fti.kind == TypeKind::Nullable && fti.isNullableValue);
    };
    if (ti.kind == TypeKind::InlineArray) {
        h = fnv1a64U64(ti.arrayLen, h);
        h = fnv1a64U64(ti.elemStride, h);
        h = fnv1a64Str(logicalTypeContractKey(ti.elemType, true), h);
        if (isValueComposite(ti.elemType)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(ti.elemType, visited), h);
        }
    } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
        h = fnv1a64U64(ti.nullableHasOffset, h);
        h = fnv1a64Str(logicalTypeContractKey(ti.elemType, true), h);
        if (isValueComposite(ti.elemType)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(ti.elemType, visited), h);
        }
    } else if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        TypeId arrElem = m_types.builtinArrayElemType(tid);
        h = fnv1a64U64(ti.elemStride, h);
        h = fnv1a64Str(logicalTypeContractKey(arrElem, true), h);
        if (isValueComposite(arrElem)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(arrElem, visited), h);
        }
    }
    h = fnv1a64U64(ti.subFields.size(), h);
    for (size_t sfi = 0; sfi < ti.subFields.size(); ++sfi) {
        const auto& sf = ti.subFields[sfi];
        std::string sfKey = (hasGdk && sfi < gdk.subFieldKeys.size()) ? gdk.subFieldKeys[sfi] : logicalTypeContractKey(sf.type, true);
        h = fnv1a64U64(sf.offset, h);
        h = fnv1a64U64(sf.count, h);
        h = fnv1a64U64(sf.stride, h);
        h = fnv1a64Str(sfKey, h);
        if (isValueComposite(sf.type)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(hasGdk ? m_types.canonicalOf(sf.type) : sf.type, visited), h);
        }
    }
    h = fnv1a64U64(ti.fields.size(), h);
    for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
        const auto& f = ti.fields[fi];
        std::string fKey = (hasGdk && fi < gdk.fieldKeys.size()) ? gdk.fieldKeys[fi] : logicalTypeContractKey(f.type, true);
        h = fnv1a64Str(f.name + ":" + fKey, h);
        h = fnv1a64U64(f.offset, h);
        h = fnv1a64U64(f.explicitAlign, h);
        if (isValueComposite(f.type)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(hasGdk ? m_types.canonicalOf(f.type) : f.type, visited), h);
        }
    }
    if (ti.kind == TypeKind::Interface) {
        if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
            const auto& im = iit->second;
            h = fnv1a64U64(im.isSealed ? 1ULL : 0ULL, h);
            h = fnv1a64U64(im.isFunInterface ? 1ULL : 0ULL, h);
            if (hasGdk && !gdk.superIfaceKeys.empty()) {
                h = fnv1a64U64(gdk.superIfaceKeys.size(), h);
                for (const auto& sk : gdk.superIfaceKeys) {
                    h = fnv1a64Str(sk, h);
                }
            } else {
                h = fnv1a64U64(im.allSupers.size(), h);
                for (TypeId sup : im.allSupers) {
                    h = fnv1a64Str(logicalTypeContractKey(sup, true), h);
                }
            }
            h = fnv1a64U64(im.slots.size(), h);
            for (size_t si = 0; si < im.slots.size(); ++si) {
                const auto& sl = im.slots[si];
                h = fnv1a64U64(static_cast<uint64_t>(sl.kind), h);
                h = fnv1a64Str(sl.name, h);
                h = fnv1a64U64(sl.slotIdx, h);
                h = fnv1a64U64(sl.paramTypes.size(), h);
                for (size_t pi = 0; pi < sl.paramTypes.size(); ++pi) {
                    std::string pk = (hasGdk && si < gdk.ifaceSlotParamKeys.size() && pi < gdk.ifaceSlotParamKeys[si].size()) ? gdk.ifaceSlotParamKeys[si][pi] : logicalTypeContractKey(sl.paramTypes[pi], true);
                    h = fnv1a64Str(pk, h);
                }
                std::string rk = (hasGdk && si < gdk.ifaceSlotRetKeys.size()) ? gdk.ifaceSlotRetKeys[si] : logicalTypeContractKey(sl.returnType, true);
                h = fnv1a64Str(rk, h);
            }
        }
    }
    if (ti.kind == TypeKind::Enum) {
        h = fnv1a64U64(ti.enumVariants.size(), h);
        for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
            const auto& ev = ti.enumVariants[vi];
            h = fnv1a64Str(ev.name, h);
            h = fnv1a64U64(ev.ordinal, h);
            h = fnv1a64U64(ev.size, h);
            h = fnv1a64U64(ev.refOffsets.size(), h);
            for (uint32_t ero : ev.refOffsets) {
                h = fnv1a64U64(ero, h);
            }
            for (size_t efi = 0; efi < ev.fields.size(); ++efi) {
                const auto& ef = ev.fields[efi];
                std::string ek = (hasGdk && vi < gdk.enumVariantFieldKeys.size() && efi < gdk.enumVariantFieldKeys[vi].size()) ? gdk.enumVariantFieldKeys[vi][efi] : logicalTypeContractKey(ef.type, true);
                h = fnv1a64Str(ef.name + ":" + ek, h);
                h = fnv1a64U64(ef.offsetInEnum, h);
                if (isValueComposite(ef.type)) {
                    h = fnv1a64U64(computeTypeLayoutHashImpl(hasGdk ? m_types.canonicalOf(ef.type) : ef.type, visited), h);
                }
            }
        }
    }
    visited.erase(tid);
    return h;
}

uint64_t TypeChecker::computeTypeLayoutHash(TypeId tid) const {
    std::unordered_set<TypeId> visited;
    return computeTypeLayoutHashImpl(tid, visited);
}

uint64_t TypeChecker::computeConstValHash(const ConstVal& cv) const {
    uint64_t h = fnv1a64Str("constval:" + canonicalTypeSigString(cv.type));
    h = fnv1a64U64(static_cast<uint64_t>(cv.kind), h);
    switch (cv.kind) {
    case ConstVal::Kind::Int:
        h = fnv1a64U64(cv.intBits, h);
        break;
    case ConstVal::Kind::Float: {
        uint64_t fbits = 0;
        std::memcpy(&fbits, &cv.floatVal, sizeof(fbits));
        h = fnv1a64U64(fbits, h);
        break;
    }
    case ConstVal::Kind::Bool:
        h = fnv1a64U64(cv.boolVal ? 1ULL : 0ULL, h);
        break;
    case ConstVal::Kind::Char:
        h = fnv1a64U64(static_cast<uint64_t>(cv.charVal), h);
        break;
    case ConstVal::Kind::String:
        h = fnv1a64U64(static_cast<uint64_t>(cv.strVal.size()), h);
        h = fnv1a64Str(cv.strVal, h);
        break;
    default:
        break;
    }
    return (h == 0ULL) ? 1ULL : h;
}

void TypeChecker::recordDepConstContract(const std::string& ownerModule, const std::string& contractKey, const ConstVal& cv, const std::string& useFile) {
    if (m_suppressImportRecording || m_proof || m_collectTemplate || m_analyzingDemands || ownerModule.empty() || ownerModule == m_moduleName || contractKey.empty()) {
        return;
    }
    const FileScope* useFs = useFile.empty() ? currentFileScope() : fileScopeByPath(useFile);
    if (useFs != nullptr && useFs->isDep) {
        return;
    }
    uint64_t hash = computeConstValHash(cv);
    m_recordedConstDeps[ownerModule + "|" + contractKey] = HirEmbeddedBodyDep{HirEmbeddedBodyDep::Kind::ConstVal, ownerModule, contractKey, hash};
    recordImportedBodyContract(ownerModule, contractKey, hash);
}

std::string TypeChecker::genericFunctionKey(const std::string& prefix, const AstFuncDecl& decl) const {
    return prefix + "#" + std::to_string(overloadFingerprint(decl));
}

std::string TypeChecker::genericTypeContractKey(const AstTypeDecl& decl) const {
    for (const auto& [name, list] : m_genericTypes)
        for (const auto& t : list)
            if (t.astDecl == &decl)
                return "gtype:" + (t.ownerNamespace.empty() ? t.ownerModule : t.ownerNamespace) + "::" + t.name;
    return {};
}

// 经接口分派的调用没有被调函数签名，默认值按接口声明及方法位置命名，参数槽含接收器
std::string TypeChecker::interfaceDefaultKey(TypeId iface, const InterfaceMethodSig& method, size_t slot) const {
    auto it = m_interfaces.find(iface);
    if (it == m_interfaces.end() || !it->second.astDecl)
        return {};
    const auto& decl = *it->second.astDecl;
    auto type = m_types.get(iface).genericBaseName.empty() ? "type:" + m_types.get(iface).mangleName : genericTypeContractKey(decl);
    auto m = std::ranges::find_if(decl.methods, [&](const AstFuncDecl& f) { return &f == method.astDecl; });
    if (type.empty() || m == decl.methods.end())
        return {};
    return "default:" + type + "." + m->name + "#" + std::to_string(m - decl.methods.begin()) + ":" + std::to_string(slot);
}

// 默认值随所属模板命名：普通声明用导出符号，泛型函数用模板键，泛型类型成员用类型键及成员位置
std::string TypeChecker::defaultContractKey(const FuncSig& sig, size_t slot) {
    std::string owner;
    if (m_types.isValid(sig.ownerStructType) && !m_types.get(sig.ownerStructType).genericBaseName.empty()) {
        const AstTypeDecl* type = nullptr;
        if (auto it = m_structs.find(sig.ownerStructType); it != m_structs.end())
            type = it->second.astDecl;
        else if (auto iface = m_interfaces.find(sig.ownerStructType); iface != m_interfaces.end())
            type = iface->second.astDecl;
        owner = type ? genericTypeContractKey(*type) : std::string{};
        if (owner.empty())
            return {};
        if (sig.isCtor) {
            owner += sig.name.substr(sig.name.rfind('.'));
        } else {
            auto it = std::ranges::find_if(type->methods, [&](const AstFuncDecl& m) { return &m == sig.astDecl; });
            if (it == type->methods.end())
                return {};
            owner += "." + it->name + "#" + std::to_string(it - type->methods.begin());
        }
    } else if (sig.astDecl && !sig.astDecl->typeParams.empty()) {
        auto ns = sig.ownerNamespace.empty() ? sig.ownerModule : sig.ownerNamespace;
        auto symbol = m_types.isValid(sig.ownerStructType) ? m_types.get(sig.ownerStructType).mangleName + "." + sig.astDecl->name : sig.astDecl->name;
        owner = genericFunctionKey("gfunc:" + ns + "::" + symbol, *sig.astDecl);
    } else {
        owner = computeFuncExportSymbolKey(sig);
    }
    return "default:" + owner + ":" + std::to_string(slot);
}

void TypeChecker::recordImportedBodyContract(const std::string& depMod, const std::string& bodyKey, uint64_t hash) {
    if (m_suppressImportRecording || depMod.empty() || depMod == m_moduleName || hash == 0) {
        return;
    }
    std::string fullKey = depMod + "|" + bodyKey;
    m_recordedBodyContracts[fullKey] = hash;
}

void TypeChecker::recordImportedTypeContract(TypeId tid) {
    if (m_suppressImportRecording || !m_types.isValid(tid)) {
        return;
    }
    TypeId canon = m_types.canonicalOf(tid);
    auto sit = m_structs.find(canon);
    if (sit != m_structs.end() && sit->second.isDep && !sit->second.ownerModule.empty() && sit->second.ownerModule != m_moduleName && (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi)) {
        m_recordedImportedTypes.insert(canon);
    } else if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end() && iit->second.isDep && !iit->second.ownerModule.empty() && iit->second.ownerModule != m_moduleName &&
                                                    (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi) && m_types.get(canon).genericBaseName.empty()) {
        m_recordedImportedTypes.insert(canon);
    }
}

void TypeChecker::collectUsedImportedTypes(const HirModule& mod) {
    std::unordered_set<TypeId> visitedTypes;
    auto visitType = [&](auto& self, TypeId tid) -> void {
        if (!m_types.isValid(tid)) {
            return;
        }
        TypeId canon = m_types.canonicalOf(tid);
        if (!visitedTypes.insert(canon).second) {
            return;
        }
        const TypeInfo& ti = m_types.get(canon);
        if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
            self(self, ti.elemType);
            return;
        }
        if (ti.kind == TypeKind::Function) {
            for (TypeId pt : ti.funcParamTypes) {
                self(self, pt);
            }
            self(self, ti.funcReturnType);
            return;
        }
        for (TypeId ga : ti.genericDisplayArgs) {
            self(self, ga);
        }
        for (TypeId implIface : ti.implementedInterfaces) {
            self(self, implIface);
        }
        if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
            if (iit->second.isDep && !iit->second.ownerModule.empty() && iit->second.ownerModule != m_moduleName && (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi) && ti.genericBaseName.empty()) {
                m_recordedImportedTypes.insert(canon);
            }
            for (TypeId sup : iit->second.allSupers) {
                self(self, sup);
            }
        }
        auto sit = m_structs.find(canon);
        if (sit != m_structs.end()) {
            if (sit->second.isDep && !sit->second.ownerModule.empty() && sit->second.ownerModule != m_moduleName && (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi)) {
                m_recordedImportedTypes.insert(canon);
            }
            for (const auto& f : ti.fields) {
                self(self, f.type);
            }
            for (const auto& ev : ti.enumVariants) {
                for (const auto& ef : ev.fields) {
                    self(self, ef.type);
                }
            }
        }
    };

    auto visit = [&](TypeId type) { visitType(visitType, type); };
    walkHir(mod, [&]<class N>(const N& n) {
        if constexpr (std::is_same_v<N, HirFunction>) {
            if (n.isImported || n.isBuiltin || n.isPrelude)
                return false;
            visit(n.returnType);
            for (auto& p : n.params)
                visit(p.type);
        } else if constexpr (std::is_same_v<N, HirExpr>) {
            visit(n.type);
            visit(n.castTargetType);
            visit(n.closureEnvType);
            for (auto& entry : n.whenEntries)
                for (auto& c : entry.conditions)
                    visit(c.targetType);
        } else if constexpr (std::is_same_v<N, HirLValue>) {
            visit(n.rootType);
            for (auto& step : n.steps)
                visit(step.resultType);
        } else if constexpr (std::is_same_v<N, HirStmt>) {
            visit(n.varType);
            visit(n.forElemType);
            visit(n.forIterObjType);
            for (auto& d : n.destructureItems)
                visit(d.varType);
        } else if constexpr (std::is_same_v<N, HirGlobalVar>)
            visit(n.type);
        return true;
    });
    for (TypeId tid : m_typeOrder) {
        TypeId canon = m_types.canonicalOf(tid);
        auto sit = m_structs.find(canon);
        if (sit == m_structs.end() || sit->second.isDep) {
            continue;
        }
        visitType(visitType, canon);
    }
}

void TypeChecker::materializeSharedGenericExports(HirModule& mod) {
    // 对本模块的 public / @PublishedApi 泛型类型，若满足全引用共享物化条件（无 AnyValue / 自引用约束 / 运行期类型依赖），
    // 自动物化规范引用共享实例（如 ArrayList<AnyRef>、HashMap<AnyRef, AnyRef>）并导出，供下游零重复代码共享（B3-5 + B5-2）
    std::vector<std::pair<std::string, std::string>> targets;
    for (const auto& [name, list] : m_genericTypes) {
        (void)name;
        for (const auto& gt : list) {
            if (gt.isDep || gt.astDecl == nullptr) {
                continue;
            }
            if (gt.astDecl->visibility != AstVisibility::Public && !gt.isPublishedApi) {
                continue;
            }
            if (canPreMaterializeSharedGeneric(gt)) {
                targets.push_back({gt.name, gt.sourceFile});
            }
        }
    }
    for (const auto& [bn, srcFile] : targets) {
        const auto* gt = lookupGenericTypeTemplate(bn, srcFile);
        if (gt == nullptr || gt->astDecl == nullptr) {
            continue;
        }
        std::vector<TypeId> sharedArgs;
        sharedArgs.reserve(gt->astDecl->typeParams.size());
        for (const auto& tp : gt->astDecl->typeParams) {
            sharedArgs.push_back(resolveSharedRefTypeParamBinding(tp.name, gt->astDecl->typeParams, gt->astDecl->whereConstraints, gt->sourceFile));
        }
        m_preMaterializingSharedType = true;
        (void)instantiateGenericType(bn, sharedArgs, gt->astDecl->loc, gt->sourceFile);
        m_preMaterializingSharedType = false;
    }
    if (m_moduleName == "std") {
        if (auto arrIt = m_genericTypes.find("Array"); arrIt != m_genericTypes.end()) {
            for (const auto& gt : arrIt->second) {
                if (!gt.isDep && gt.astDecl != nullptr && gt.astDecl->typeParams.size() == 1u) {
                    const TypeId builtinPrimTypes[] = {m_types.booleanType(), m_types.byteType(),  m_types.shortType(), m_types.intType(),   m_types.longType(),  m_types.ubyteType(),  m_types.ushortType(),
                                                       m_types.uintType(),    m_types.ulongType(), m_types.nintType(),  m_types.nuintType(), m_types.floatType(), m_types.doubleType(), m_types.charType()};
                    for (TypeId primTid : builtinPrimTypes) {
                        (void)instantiateGenericType("Array", {primTid}, gt.astDecl->loc, gt.sourceFile);
                    }
                    break;
                }
            }
        }
    }
    drainPendingGenericInstantiations(mod);
}

void TypeChecker::materializeSharedFunctions(const std::vector<ModuleFileInput>& files, HirModule& mod) {
    // 未使用函数可能只对部分值类型成立。试检使用独立的诊断、符号表和实例缓存。
    // 先整批尝试，失败再二分，避免合法库每个声明都重建一次前端。
    struct Candidate {
        const AstFuncDecl* decl;
        std::string owner;
    };
    std::vector<Candidate> candidates;
    auto collect = [&](const AstFuncDecl* decl, const auto& groups, const std::string& owner) {
        if (decl->typeParams.empty() || decl->isInline || !decl->body)
            return;
        auto group = groups.find(decl->name);
        if (group == groups.end())
            return;
        for (auto& t : group->second) {
            if (t.astDecl != decl || t.isDep || (decl->visibility != AstVisibility::Public && !t.isPublishedApi))
                continue;
            if (std::find(t.paramNeedsRuntimeType.begin(), t.paramNeedsRuntimeType.end(), true) != t.paramNeedsRuntimeType.end())
                continue;
            bool valueOnly = false;
            for (auto& p : decl->typeParams)
                valueOnly |= p.hasUpperBound && p.upperBound.name == "AnyValue";
            for (auto& c : decl->whereConstraints)
                valueOnly |= c.bound.name == "AnyValue";
            if (!valueOnly)
                candidates.push_back({decl, owner});
        }
    };
    for (auto* decl : m_allFuncs)
        collect(decl, decl->hasReceiver ? m_genericExtFuncs : m_genericFuncs, {});
    for (auto id : m_typeOrder) {
        auto& meta = m_structs.at(id);
        const auto& type = m_types.get(id);
        if (meta.isDep || !meta.astDecl || (meta.visibility != AstVisibility::Public && !meta.isPublishedApi) || m_types.canonicalOf(id) != id || std::ranges::find(type.genericArgIsShared, false) != type.genericArgIsShared.end())
            continue;
        for (auto& method : meta.astDecl->methods)
            collect(&method, meta.genericMethods, type.mangleName);
    }
    using Batch = std::span<const Candidate>;
    auto generate = [](TypeChecker& tc, HirModule& out, Batch batch) {
        auto saved = tc.m_currentFile;
        tc.m_hirMod = &out;
        for (auto& [decl, owner] : batch) {
            auto* methods = decl->hasReceiver ? &tc.m_genericExtFuncs : &tc.m_genericFuncs;
            if (!owner.empty()) {
                auto found = std::ranges::find_if(tc.m_typeOrder, [&](TypeId id) { return tc.m_types.get(id).mangleName == owner && tc.m_types.canonicalOf(id) == id; });
                if (found == tc.m_typeOrder.end()) {
                    tc.m_diag.error(decl->loc, "missing generic owner " + owner);
                    break;
                }
                methods = &tc.m_structs.at(*found).genericMethods;
            }
            auto& groups = *methods;
            for (auto& t : groups.at(decl->name)) {
                if (t.astDecl != decl)
                    continue;
                tc.m_currentFile = t.sourceFile;
                std::vector<TypeId> args, params;
                // 先把约束里的自引用规范化，再以实际接口约束建立外层共享作用域。
                GenericTypeArgScope scope;
                if (!owner.empty())
                    scope.bindings = tc.m_structs.at(t.ownerStructType).typeParamBindings;
                for (auto& p : decl->typeParams)
                    scope.bindings[p.name] = tc.m_types.anyRefType();
                tc.m_typeParamStack.push_back(scope);
                for (auto& p : decl->typeParams) {
                    auto bound = tc.resolveSharedRefTypeParamBinding(p.name, decl->typeParams, decl->whereConstraints, t.sourceFile);
                    args.push_back(tc.m_types.canonicalOf(bound));
                    scope.bindings[p.name] = args.back();
                }
                tc.m_typeParamStack.back() = std::move(scope);
                bool savedInstantiation = tc.m_inGenericInstantiation;
                tc.m_inGenericInstantiation = true;
                bool shared = false;
                TypeId result = INVALID_TYPE_ID;
                if (!tc.m_diag.hasErrors())
                    tc.instantiateGenericFunc(t, 0, args, decl->loc, shared, result, params);
                tc.m_inGenericInstantiation = savedInstantiation;
                tc.m_typeParamStack.pop_back();
                break;
            }
            if (tc.m_diag.hasErrors())
                break;
        }
        if (!tc.m_diag.hasErrors())
            tc.drainPendingGenericInstantiations(out);
        tc.m_currentFile = saved;
    };
    auto probe = [&](auto& self, Batch batch) -> void {
        if (batch.empty())
            return;
        auto start = m_timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        DiagnosticEngine diagnostics(m_sourceFile);
        {
            auto trial = std::make_unique<TypeChecker>(m_moduleName, m_sourceFile, diagnostics);
            trial->m_probingShared = true;
            trial->m_plan = m_plan;
            trial->m_logical = m_logical;
            trial->m_symExprCheckBindings = m_symExprCheckBindings;
            trial->m_symWhenCondBindings = m_symWhenCondBindings;
            trial->m_symCallArgBindings = m_symCallArgBindings;
            trial->m_declParamNeedsWitness = m_declParamNeedsWitness;
            trial->m_declParamForceSpecialize = m_declParamForceSpecialize;
            trial->m_typeDeclParamNeedsRuntime = m_typeDeclParamNeedsRuntime;
            HirModule scratch;
            trial->checkDeclarations(files, scratch);
            if (!diagnostics.hasErrors())
                generate(*trial, scratch, batch);
        }
        if (m_timings)
            m_timings->sharedMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (!diagnostics.hasErrors()) {
            generate(*this, mod, batch);
        } else if (batch.size() > 1) {
            self(self, batch.first(batch.size() / 2));
            self(self, batch.subspan(batch.size() / 2));
        }
    };
    probe(probe, candidates);
}

void TypeChecker::synthesizeModuleAccessors(HirModule& mod) {
    // 1. 为本模块所有 public / @PublishedApi 顶层全局变量生成导出 getter/setter，方便下游跨模块访问
    for (const auto& [gkey, gi] : m_globals) {
        if (gi.isDep || gi.isConst) {
            continue;
        }
        if (gi.visibility != AstVisibility::Public && !gi.isPublishedApi) {
            continue;
        }
        std::string ns = gi.ownerNamespace.empty() ? m_moduleName : gi.ownerNamespace;
        std::string shortName = gkey;
        auto dotPos = shortName.rfind('.');
        if (dotPos != std::string::npos) {
            shortName = shortName.substr(dotPos + 1);
        }
        // 生成 getter: __yk_gget_<ns>.<name>(): T
        {
            uint32_t getFid = static_cast<uint32_t>(m_funcSigs.size());
            FuncSig sig;
            sig.id = getFid;
            sig.name = "__yk_gget_" + ns + "." + shortName;
            sig.sourceFile = m_sourceFile;
            sig.visibility = AstVisibility::Public;
            sig.returnType = gi.type;
            sig.returnTypeKnown = true;
            sig.ownerModule = m_moduleName;
            sig.ownerNamespace = ns;
            sig.isSyntheticExportHelper = true;
            sig.exportSymbolKey = ns + "::__gget." + shortName + "()->" + canonicalTypeSigString(gi.type);
            m_funcSigs.push_back(sig);

            HirFunction hf;
            hf.id = getFid;
            hf.loc = gi.loc;
            hf.sourceFile = m_sourceFile;
            hf.ownerNamespace = ns;
            hf.name = sig.name;
            hf.returnType = gi.type;
            hf.isExprBody = true;
            auto gRef = std::make_unique<HirExpr>();
            gRef->kind = HirExpr::Kind::GlobalRef;
            gRef->loc = gi.loc;
            gRef->symbolId = gi.id;
            gRef->type = gi.type;
            hf.body = std::move(gRef);
            mod.functions.push_back(std::move(hf));
        }
        if (!gi.isVal) {
            uint32_t setFid = static_cast<uint32_t>(m_funcSigs.size());
            FuncSig sig;
            sig.id = setFid;
            sig.name = "__yk_gset_" + ns + "." + shortName;
            sig.sourceFile = m_sourceFile;
            sig.visibility = AstVisibility::Public;
            sig.paramNames = {"value"};
            sig.paramTypes = {gi.type};
            sig.paramDefaults = {nullptr};
            sig.returnType = m_types.unitType();
            sig.returnTypeKnown = true;
            sig.ownerModule = m_moduleName;
            sig.ownerNamespace = ns;
            sig.isSyntheticExportHelper = true;
            sig.exportSymbolKey = ns + "::__gset." + shortName + "(" + canonicalTypeSigString(gi.type) + ")->Unit";
            m_funcSigs.push_back(sig);

            HirFunction hf;
            hf.id = setFid;
            hf.loc = gi.loc;
            hf.sourceFile = m_sourceFile;
            hf.ownerNamespace = ns;
            hf.name = sig.name;
            hf.params.push_back(HirParam{0u, gi.loc, "value", gi.type});
            hf.returnType = m_types.unitType();
            hf.localCount = 1u;
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = gi.loc;
            blk->type = m_types.unitType();
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = gi.loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Global;
            assign->lvalue.rootId = gi.id;
            assign->lvalue.rootType = gi.type;
            auto pRef = std::make_unique<HirExpr>();
            pRef->kind = HirExpr::Kind::ParamRef;
            pRef->loc = gi.loc;
            pRef->symbolId = 0u;
            pRef->type = gi.type;
            assign->value = std::move(pRef);
            blk->stmts.push_back(std::move(assign));
            hf.body = std::move(blk);
            mod.functions.push_back(std::move(hf));
        }
    }

    // 2. 为本模块所有 public / @PublishedApi 单例（object / companion）生成导出 getter
    for (TypeId tid : m_typeOrder) {
        const auto& meta = m_structs[tid];
        if (meta.isDep || !meta.isSingleton || meta.singletonId == INVALID_LIR_ID) {
            continue;
        }
        if (meta.visibility != AstVisibility::Public && !meta.isPublishedApi) {
            continue;
        }
        std::string ns = meta.ownerNamespace.empty() ? m_moduleName : meta.ownerNamespace;
        std::string tname = m_types.get(tid).mangleName;
        uint32_t getFid = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = getFid;
        sig.name = "__yk_sget_" + tname;
        sig.sourceFile = m_sourceFile;
        sig.visibility = AstVisibility::Public;
        sig.returnType = tid;
        sig.returnTypeKnown = true;
        sig.ownerModule = m_moduleName;
        sig.ownerNamespace = ns;
        sig.isSyntheticExportHelper = true;
        sig.exportSymbolKey = ns + "::__sget." + tname + "()->" + canonicalTypeSigString(tid);
        m_funcSigs.push_back(sig);

        HirFunction hf;
        hf.id = getFid;
        hf.loc = SourceLoc{1, 1, 0, 0};
        hf.sourceFile = m_sourceFile;
        hf.ownerNamespace = ns;
        hf.name = sig.name;
        hf.returnType = tid;
        hf.isExprBody = true;
        auto sRef = std::make_unique<HirExpr>();
        sRef->kind = HirExpr::Kind::GetSingleton;
        sRef->symbolId = meta.singletonId;
        sRef->type = tid;
        hf.body = std::move(sRef);
        mod.functions.push_back(std::move(hf));
    }

    // 3. 为本模块 public 非泛型 class 与 struct 的 public 存储属性生成导出访问器，供宿主类型绑定调用（M6.2a/M6.2b）
    for (TypeId tid : m_typeOrder) {
        auto sit = m_structs.find(tid);
        if (sit == m_structs.end()) {
            continue;
        }
        auto& meta = sit->second;
        TypeKind tk = m_types.get(tid).kind;
        if (meta.isDep || (!meta.ownerModule.empty() && meta.ownerModule != m_moduleName) || (tk != TypeKind::Class && tk != TypeKind::Struct) || !isPublicHostContractNominalType(tid)) {
            continue;
        }
        bool isClass = (tk == TypeKind::Class);
        std::string ns = meta.ownerNamespace.empty() ? m_moduleName : meta.ownerNamespace;
        std::string tname = m_types.get(tid).mangleName;
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit == meta.props.end()) {
                continue;
            }
            auto& pm = pit->second;
            if (pm.isConst || pm.visibility != AstVisibility::Public || !pm.hasBackingField || pm.physicalFieldIndex == INVALID_LIR_ID) {
                continue;
            }
            if (pm.getterFuncId == INVALID_LIR_ID && pm.hostGetterFuncId == INVALID_LIR_ID) {
                uint32_t getFid = static_cast<uint32_t>(m_funcSigs.size());
                FuncSig sig;
                sig.id = getFid;
                sig.name = "__yk_pget_" + tname + "." + pname;
                sig.sourceFile = meta.sourceFile;
                sig.visibility = AstVisibility::Public;
                sig.isClassMethod = isClass;
                sig.isStructMethod = !isClass;
                sig.ownerStructType = tid;
                sig.paramNames = {"this"};
                sig.paramTypes = {tid};
                sig.paramDefaults = {nullptr};
                sig.returnType = pm.type;
                sig.returnTypeKnown = true;
                sig.ownerModule = m_moduleName;
                sig.ownerNamespace = ns;
                sig.isSyntheticExportHelper = true;
                sig.exportSymbolKey = tname + "::<get-" + pname + ">(" + canonicalTypeSigString(tid) + ")->" + canonicalTypeSigString(pm.type);
                m_funcSigs.push_back(sig);

                HirFunction hf;
                hf.id = getFid;
                hf.loc = pm.loc;
                hf.sourceFile = meta.sourceFile;
                hf.ownerNamespace = ns;
                hf.name = sig.name;
                hf.isClassMethod = isClass;
                hf.isStructMethod = !isClass;
                hf.isFieldAccessor = true;
                hf.ownerStructType = tid;
                hf.params.push_back(HirParam{0u, pm.loc, "this", tid});
                hf.returnType = pm.type;
                hf.localCount = 1u;
                hf.isExprBody = true;

                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::ParamRef;
                thisRef->loc = pm.loc;
                thisRef->symbolId = 0u;
                thisRef->type = tid;

                auto fld = std::make_unique<HirExpr>();
                fld->kind = isClass ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
                fld->loc = pm.loc;
                fld->type = pm.type;
                fld->object = std::move(thisRef);
                fld->fieldIndex = pm.physicalFieldIndex;

                if (pm.isLateinit) {
                    auto chk = std::make_unique<HirExpr>();
                    chk->kind = HirExpr::Kind::LateinitCheck;
                    chk->loc = pm.loc;
                    chk->type = pm.type;
                    chk->lateinitPropName = pname;
                    chk->object = std::move(fld);
                    fld = std::move(chk);
                }
                hf.body = std::move(fld);
                mod.functions.push_back(std::move(hf));
                pm.hostGetterFuncId = getFid;
            }
            if (!pm.isVal && pm.setterVisibility == AstVisibility::Public && pm.setterFuncId == INVALID_LIR_ID && pm.hostSetterFuncId == INVALID_LIR_ID) {
                uint32_t setFid = static_cast<uint32_t>(m_funcSigs.size());
                FuncSig sig;
                sig.id = setFid;
                sig.name = "__yk_pset_" + tname + "." + pname;
                sig.sourceFile = meta.sourceFile;
                sig.visibility = AstVisibility::Public;
                sig.isClassMethod = isClass;
                sig.isStructMethod = !isClass;
                sig.isMutating = !isClass;
                sig.ownerStructType = tid;
                sig.paramNames = {"this", "value"};
                sig.paramTypes = {tid, pm.type};
                sig.paramDefaults = {nullptr, nullptr};
                sig.returnType = m_types.unitType();
                sig.returnTypeKnown = true;
                sig.ownerModule = m_moduleName;
                sig.ownerNamespace = ns;
                sig.isSyntheticExportHelper = true;
                sig.exportSymbolKey = tname + "::<set-" + pname + ">(" + canonicalTypeSigString(tid) + "," + canonicalTypeSigString(pm.type) + ")->Unit";
                m_funcSigs.push_back(sig);

                HirFunction hf;
                hf.id = setFid;
                hf.loc = pm.loc;
                hf.sourceFile = meta.sourceFile;
                hf.ownerNamespace = ns;
                hf.name = sig.name;
                hf.isClassMethod = isClass;
                hf.isStructMethod = !isClass;
                hf.isMutating = !isClass;
                hf.isFieldAccessor = true;
                hf.ownerStructType = tid;
                hf.params.push_back(HirParam{0u, pm.loc, "this", tid});
                hf.params.push_back(HirParam{1u, pm.loc, "value", pm.type});
                hf.returnType = m_types.unitType();
                hf.localCount = 2u;

                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->loc = pm.loc;
                blk->type = m_types.unitType();

                auto assign = std::make_unique<HirStmt>();
                assign->kind = HirStmt::Kind::Assign;
                assign->loc = pm.loc;
                assign->assignOp = AssignOp::Assign;
                assign->lvalue.rootKind = HirLValue::RootKind::Local;
                assign->lvalue.rootId = 0u;
                assign->lvalue.rootType = tid;
                HirLValueStep step;
                step.kind = isClass ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;
                step.loc = pm.loc;
                step.fieldIndex = pm.physicalFieldIndex;
                step.resultType = pm.type;
                assign->lvalue.steps.push_back(std::move(step));

                auto valRef = std::make_unique<HirExpr>();
                valRef->kind = HirExpr::Kind::ParamRef;
                valRef->loc = pm.loc;
                valRef->symbolId = 1u;
                valRef->type = pm.type;
                assign->value = std::move(valRef);

                blk->stmts.push_back(std::move(assign));
                hf.body = std::move(blk);
                mod.functions.push_back(std::move(hf));
                pm.hostSetterFuncId = setFid;
            }
        }
    }
}

void TypeChecker::resolveInstanceOwners(HirModule& mod) {
    for (auto& fn : mod.functions) {
        auto& sig = m_funcSigs[fn.id];
        if (sig.isBuiltin || sig.isPrelude)
            continue;

        bool isMethodLevelGeneric = (sig.astDecl != nullptr && !sig.astDecl->typeParams.empty());
        // 使用方仍检查实际请求的模板，以便在真实调用时报告延迟诊断，全共享实例只保留定义方的入口
        bool sharedOwner = !m_types.isValid(sig.ownerStructType) || (m_structs.contains(sig.ownerStructType) && m_structs.at(sig.ownerStructType).isDep &&
                                                                     std::ranges::find(m_types.get(sig.ownerStructType).genericArgIsShared, false) == m_types.get(sig.ownerStructType).genericArgIsShared.end());
        if (isMethodLevelGeneric && !sig.isInline && sharedOwner && !sig.ownerModule.empty() && sig.ownerModule != m_moduleName && (sig.visibility == AstVisibility::Public || sig.isPublishedApi) && !fn.canonicalArguments.empty() &&
            std::ranges::all_of(fn.canonicalArguments, [&](TypeId t) { return t == m_types.anyRefType(); }) && std::find(fn.runtimeTypeRequired.begin(), fn.runtimeTypeRequired.end(), true) == fn.runtimeTypeRequired.end()) {
            sig.isDep = true;
            fn.body.reset();
        }
        if (!sig.isDep && !isMethodLevelGeneric && m_types.isValid(sig.ownerStructType)) {
            bool ownerIsDep = false;
            std::string ownerMod;
            std::string ownerNs;
            auto sit = m_structs.find(sig.ownerStructType);
            if (sit != m_structs.end()) {
                ownerIsDep = sit->second.isDep;
                ownerMod = sit->second.ownerModule;
                ownerNs = sit->second.ownerNamespace;
            } else {
                auto iit = m_interfaces.find(sig.ownerStructType);
                if (iit != m_interfaces.end()) {
                    ownerIsDep = iit->second.isDep;
                    ownerMod = iit->second.ownerModule;
                    ownerNs = iit->second.ownerNamespace;
                }
            }
            if (ownerIsDep && !ownerMod.empty() && ownerMod != m_moduleName) {
                // 非泛型类型或全共享引用泛型由定义模块导出；含值类型特化实参的泛型在当前模块本地编译
                const TypeInfo& oti = m_types.get(sig.ownerStructType);
                bool hasValueSpec = false;
                for (bool sh : oti.genericArgIsShared) {
                    if (!sh) {
                        hasValueSpec = true;
                        break;
                    }
                }
                if (!hasValueSpec) {
                    sig.isDep = true;
                    sig.ownerModule = ownerMod;
                    sig.ownerNamespace = ownerNs;
                }
            }
        }
        fn.declarationModule = sig.ownerModule;
        fn.privateDependency = !isModuleApiDep(sig.ownerModule);
        if (sig.isDep && !sig.isInline) {
            fn.isImported = true;
            fn.importModule = sig.ownerModule;
        }
    }
}

void TypeChecker::finalizeModuleContractsAndImports(HirModule& mod) {
    mod.exportedTypeContracts.clear();
    mod.importedTypeContracts.clear();
    mod.exportedBodyContracts.clear();
    mod.importedBodyContracts.clear();
    mod.hostTypeContracts.clear();
    mod.valueArrayDescs.clear();
    mod.nativeRequirements.clear();
    mod.hostExportFuncs.clear();
    mod.varBoxValueTypes.clear();
    mod.samWrapperIfaceTypes.clear();
    mod.interfaceContractHashes.clear();
    mod.genericDeclLogicalKeys.clear();
    mod.typeCaptureIdentities.clear();
    mod.typeIsPrivate.clear();
    for (const auto& [valTid, boxTid] : m_varBoxClasses) {
        mod.varBoxValueTypes[boxTid] = valTid;
    }
    for (const auto& [ifaceTid, info] : m_samWrappers) {
        mod.samWrapperIfaceTypes[info.classType] = ifaceTid;
    }
    for (TypeId iid : m_ifaceOrder) {
        TypeId canon = m_types.canonicalOf(iid);
        if (!m_types.get(canon).genericBaseName.empty() && !mod.genericDeclLogicalKeys.contains(canon)) {
            auto gdk = buildGenericDeclLogicalKeys(canon);
            if (!gdk.complete && !m_diag.hasErrors()) {
                diagError(m_sourceFile, SourceLoc{}, "cannot establish logical declaration contract for generic type '" + m_types.nameOf(canon) + "'");
            }
            mod.genericDeclLogicalKeys.emplace(canon, std::move(gdk));
        }
        mod.interfaceContractHashes[canon] = computeTypeLayoutHash(canon);
        if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
            mod.typeIsPrivate[canon] = (iit->second.visibility == AstVisibility::Private);
        }
    }
    for (TypeId tid : m_typeOrder) {
        TypeId canon = m_types.canonicalOf(tid);
        if (!m_types.get(canon).genericBaseName.empty() && !mod.genericDeclLogicalKeys.contains(canon)) {
            auto gdk = buildGenericDeclLogicalKeys(canon);
            if (!gdk.complete && !m_diag.hasErrors()) {
                diagError(m_sourceFile, SourceLoc{}, "cannot establish logical declaration contract for generic type '" + m_types.nameOf(canon) + "'");
            }
            mod.genericDeclLogicalKeys.emplace(canon, std::move(gdk));
        }
        if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
            mod.typeIsPrivate[canon] = (sit->second.visibility == AstVisibility::Private);
            if (!sit->second.captureOrigins.empty()) {
                std::vector<HirCaptureIdentity> cids;
                cids.reserve(sit->second.captureOrigins.size());
                for (const auto& o : sit->second.captureOrigins) {
                    cids.push_back(HirCaptureIdentity{static_cast<uint8_t>(o.kind == CaptureOrigin::Kind::This ? 2u : (o.storageIsParam && !o.isBoxed ? 1u : 0u)), static_cast<uint8_t>(o.isBoxed ? 1u : 0u), o.shadowRank, o.varName,
                                                      o.semanticType, o.storageType});
                }
                mod.typeCaptureIdentities[canon] = std::move(cids);
            }
        }
    }
    for (size_t fi = 0; fi < m_funcSigs.size() && fi < mod.functions.size(); ++fi) {
        mod.functions[fi].isPrivate = (m_funcSigs[fi].visibility == AstVisibility::Private);
    }
    // 3. 标记所有本模块导出函数 & 依赖模块导入函数的 symbolKey / sigHash
    std::unordered_set<std::string> usedDepModules;
    for (const auto& d : m_depModuleOrder) {
        usedDepModules.insert(d);
    }
    for (size_t fi = 0; fi < m_funcSigs.size() && fi < mod.functions.size(); ++fi) {
        auto& sig = m_funcSigs[fi];
        auto& hf = mod.functions[fi];
        if (sig.isBuiltin || sig.isPrelude) {
            continue;
        }
        if (sig.isSyntheticExportHelper && !sig.isDep) {
            hf.isExported = true;
            hf.exportSymbolKey = sig.exportSymbolKey;
            hf.sigHash = computeFuncSigHash(sig);
            continue;
        }
        const auto& depMod = sig.ownerModule;
        if (sig.isDep) {
            if (sig.isInline) {
                continue;
            }

            if (hf.exportSymbolKey.empty()) {
                hf.exportSymbolKey = computeFuncExportSymbolKey(sig);
            }
            if (hf.sigHash == 0u) {
                hf.sigHash = computeFuncSigHash(sig);
            }
            if (!depMod.empty() && depMod != m_moduleName) {
                usedDepModules.insert(depMod);
            }
            continue;
        }
        if (hf.isExported) {
            continue;
        }
        bool isPubOrPublished = (sig.visibility == AstVisibility::Public || sig.isPublishedApi);
        if (!isPubOrPublished && m_types.isValid(sig.ownerStructType)) {
            auto endsWith = [&](const std::string& suf) { return sig.name.size() >= suf.size() && sig.name.compare(sig.name.size() - suf.size(), suf.size(), suf) == 0; };
            auto sit = m_structs.find(sig.ownerStructType);
            if (sit != m_structs.end() && (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi)) {
                if ((sig.isCtor && !sig.isSingletonInit) || endsWith(".toString") || endsWith(".hashCode") || endsWith(".equals") || endsWith(".copy") || sig.name.find(".component") != std::string::npos ||
                    sig.name.find(".<iface_") != std::string::npos || sig.name.find(".<delegate_") != std::string::npos) {
                    isPubOrPublished = true;
                }
            } else {
                auto iit = m_interfaces.find(sig.ownerStructType);
                if (iit != m_interfaces.end() && (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi)) {
                    if (endsWith("$default")) {
                        isPubOrPublished = true;
                    }
                }
            }
        }
        bool ownedByCurrentMod = sig.ownerModule.empty() || sig.ownerModule == m_moduleName;
        if (isPubOrPublished && ownedByCurrentMod && !sig.isInline && !hf.isClosureEntry) {
            hf.isExported = true;
            hf.exportSymbolKey = computeFuncExportSymbolKey(sig);
            hf.sigHash = computeFuncSigHash(sig);
        }
    }

    // 源码符号键始终使用逻辑签名，链接摘要覆盖实际入口的物理参数布局以及逻辑类型见证槽绑定（B8-1 第 4 点）
    for (auto& fn : mod.functions) {
        if (fn.id >= m_funcSigs.size() || (!fn.isExported && !fn.isImported))
            continue;
        auto& sig = m_funcSigs.at(fn.id);
        if (fn.params.size() == sig.paramTypes.size() && fn.witnessSlots.empty())
            continue;
        auto hash = fnv1a64Str("implementation", fn.sigHash);
        for (auto& p : fn.params) {
            TypeId canonParam = m_types.canonicalOf(p.type);
            hash = fnv1a64Str(canonicalTypeSigString(canonParam), hash);
            hash = fnv1a64U64(computeTypeLayoutHash(canonParam), hash);
        }
        if (!fn.witnessSlots.empty()) {
            hash = fnv1a64Str("witness_slots", hash);
            hash = fnv1a64U64(static_cast<uint64_t>(fn.witnessSlots.size()), hash);
            for (const auto& ws : fn.witnessSlots) {
                hash = fnv1a64U64(ws.physicalParamIndex, hash);
                hash = fnv1a64U64(ws.logicalTypeParamIndex, hash);
                hash = fnv1a64U64(ws.derivationRule, hash);
            }
        }
        fn.sigHash = hash;
    }
    // 4. 导出与导入类型布局契约（仅收集下游实际引用到的依赖 public / @PublishedApi 类型）
    std::unordered_set<std::string> seenExpTypes;
    for (TypeId tid : m_typeOrder) {
        TypeId canon = m_types.canonicalOf(tid);
        const TypeInfo& ti = m_types.get(canon);
        if (ti.isLocal) {
            continue;
        }
        auto sit = m_structs.find(canon);
        if (sit == m_structs.end() || sit->second.isDep) {
            continue;
        }
        if ((sit->second.ownerModule.empty() || sit->second.ownerModule == m_moduleName) && (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi)) {
            if (seenExpTypes.insert(ti.mangleName).second) {
                mod.exportedTypeContracts.push_back(HirContractEntry{m_moduleName, ti.mangleName, computeTypeLayoutHash(canon)});
            }
        }
    }
    for (TypeId iid : m_ifaceOrder) {
        TypeId canon = m_types.canonicalOf(iid);
        const TypeInfo& ti = m_types.get(canon);
        if (ti.isLocal || !ti.genericBaseName.empty()) {
            continue;
        }
        auto iit = m_interfaces.find(canon);
        if (iit == m_interfaces.end() || iit->second.isDep) {
            continue;
        }
        if ((iit->second.ownerModule.empty() || iit->second.ownerModule == m_moduleName) && (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi)) {
            if (seenExpTypes.insert(ti.mangleName).second) {
                mod.exportedTypeContracts.push_back(HirContractEntry{m_moduleName, ti.mangleName, computeTypeLayoutHash(canon)});
            }
        }
    }
    collectUsedImportedTypes(mod);
    std::unordered_set<std::string> seenImpTypes;
    for (TypeId tid : m_recordedImportedTypes) {
        TypeId canon = m_types.canonicalOf(tid);
        std::string depOwnerMod;
        bool depVisible = false;
        if (auto sit = m_structs.find(canon); sit != m_structs.end() && sit->second.isDep) {
            depOwnerMod = sit->second.ownerModule;
            depVisible = (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi);
        } else if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end() && iit->second.isDep && m_types.get(canon).genericBaseName.empty()) {
            depOwnerMod = iit->second.ownerModule;
            depVisible = (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi);
        }
        if (!depVisible || depOwnerMod.empty() || depOwnerMod == m_moduleName) {
            continue;
        }
        const TypeInfo& ti = m_types.get(canon);
        std::string dedup = depOwnerMod + "|" + ti.mangleName;
        if (seenImpTypes.insert(dedup).second) {
            mod.importedTypeContracts.push_back(HirContractEntry{depOwnerMod, ti.mangleName, computeTypeLayoutHash(canon)});
            usedDepModules.insert(depOwnerMod);
        }
    }

    // 5. 导出与导入内联/泛型体契约。模板本体不含形参默认值，默认值按参数槽单独导出
    std::unordered_set<std::string> seenExpBodies;
    auto exportBody = [&](const std::string& key, auto&& hash) {
        if (seenExpBodies.insert(key).second)
            mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, key, hash()});
    };
    auto exportDefaults = [&](const std::string& owner, const std::vector<AstParam>& params, size_t offset) {
        for (size_t i = 0; i < params.size(); ++i)
            if (const auto* value = params[i].defaultValue.get())
                exportBody("default:" + owner + ":" + std::to_string(offset + i), [&] { return defaultFingerprint(*value); });
    };
    for (const auto& sig : m_funcSigs) {
        if (!sig.isDep && (sig.visibility == AstVisibility::Public || sig.isPublishedApi) && (sig.ownerModule.empty() || sig.ownerModule == m_moduleName) &&
            (!m_types.isValid(sig.ownerStructType) || m_types.get(sig.ownerStructType).genericBaseName.empty()) && (!sig.astDecl || sig.astDecl->typeParams.empty()))
            for (size_t i = 0; i < sig.paramDefaults.size(); ++i)
                if (const auto* expr = sig.paramDefaults[i])
                    exportBody(defaultContractKey(sig, i), [&] { return defaultFingerprint(*expr); });
        if (!sig.isDep && sig.isInline && sig.astDecl != nullptr && (sig.visibility == AstVisibility::Public || sig.isPublishedApi))
            exportBody("inline:" + computeFuncExportSymbolKey(sig), [&] { return bodyFingerprint(*sig.astDecl); });
    }
    auto exportFunctions = [&](const auto& groups, const std::string& owner, bool defaults) {
        for (const auto& [name, list] : groups)
            for (const auto& gf : list) {
                if (gf.isDep || gf.astDecl == nullptr || (gf.astDecl->visibility != AstVisibility::Public && !hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile)))
                    continue;
                std::string ns = gf.ownerNamespace.empty() ? m_moduleName : gf.ownerNamespace;
                std::string bkey = genericFunctionKey("gfunc:" + ns + "::" + owner + name, *gf.astDecl);
                exportBody(bkey, [&] { return bodyFingerprint(*gf.astDecl); });
                if (defaults)
                    exportDefaults(bkey, gf.astDecl->params, gf.astDecl->hasReceiver || !owner.empty() ? 1 : 0);
            }
    };
    exportFunctions(m_genericFuncs, {}, true);
    exportFunctions(m_genericExtFuncs, {}, true);
    // 泛型类型的成员默认值随类型模板导出，物化实例的编码名不作默认值契约键
    for (const auto& [tid, smeta] : m_structs)
        if (!smeta.isDep && (smeta.visibility == AstVisibility::Public || smeta.isPublishedApi))
            exportFunctions(smeta.genericMethods, m_types.get(tid).mangleName + ".", m_types.get(tid).genericBaseName.empty());
    for (const auto& [id, iface] : m_interfaces)
        if (!iface.isDep && (iface.visibility == AstVisibility::Public || iface.isPublishedApi) && m_types.get(id).genericBaseName.empty())
            for (const auto& method : iface.abstractMethods)
                for (size_t i = 0; method.declaringInterface == id && i < method.paramDefaults.size(); ++i)
                    if (const auto* value = method.paramDefaults[i])
                        if (auto key = interfaceDefaultKey(id, method, i + 1); !key.empty())
                            exportBody(key, [&] { return defaultFingerprint(*value); });
    for (const auto& [name, list] : m_genericTypes) {
        (void)name;
        for (const auto& gt : list) {
            if (gt.isDep || gt.astDecl == nullptr || (gt.astDecl->visibility != AstVisibility::Public && !gt.isPublishedApi))
                continue;
            const auto& decl = *gt.astDecl;
            std::string bkey = "gtype:" + (gt.ownerNamespace.empty() ? m_moduleName : gt.ownerNamespace) + "::" + gt.name;
            exportBody(bkey, [&] { return bodyFingerprint(decl); });
            exportDefaults(bkey + ".<init>", decl.primaryParams, 0);
            for (size_t i = 0; i < decl.secondaryCtors.size(); ++i)
                exportDefaults(bkey + ".<ctor" + std::to_string(i) + ">", decl.secondaryCtors[i].params, 0);
            for (size_t i = 0; i < decl.methods.size(); ++i)
                exportDefaults(bkey + "." + decl.methods[i].name + "#" + std::to_string(i), decl.methods[i].params, 1);
        }
    }
    // 导出本模块 public / @PublishedApi 的 const val（顶层及 object / companion）值指纹，防止上游改动常量值而下游未重编
    for (const auto& [gkey, gi] : m_globals) {
        (void)gkey;
        if (gi.isDep || !gi.isConst || !gi.hasConstVal || gi.constContractKey.empty()) {
            continue;
        }
        if (gi.visibility == AstVisibility::Public || gi.isPublishedApi) {
            if (seenExpBodies.insert(gi.constContractKey).second) {
                mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, gi.constContractKey, computeConstValHash(gi.constVal)});
            }
        }
    }
    for (TypeId tid : m_typeOrder) {
        auto sit = m_structs.find(tid);
        if (sit == m_structs.end() || sit->second.isDep) {
            continue;
        }
        const auto& meta = sit->second;
        if (meta.declKind != AstTypeDeclKind::Object && meta.declKind != AstTypeDeclKind::Companion) {
            continue;
        }
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit == meta.props.end() || !pit->second.isConst || !pit->second.hasConstVal || pit->second.constContractKey.empty()) {
                continue;
            }
            if (pit->second.visibility == AstVisibility::Public || pit->second.isPublishedApi) {
                if (seenExpBodies.insert(pit->second.constContractKey).second) {
                    mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, pit->second.constContractKey, computeConstValHash(pit->second.constVal)});
                }
            }
        }
    }
    // 汇总细粒度跨模块依赖（B8-2 第 1 点），并同步生成冷装载所需的保守函数体与常量指纹（B8-2 第 3 点）
    for (const auto& p : m_pendingSharedGenericCalls) {
        if (p.calleeFuncId != INVALID_LIR_ID && p.calleeFuncId < mod.functions.size()) {
            const auto& callee = mod.functions[p.calleeFuncId];
            uint64_t bhash = p.astDecl != nullptr ? bodyFingerprint(*p.astDecl) : 0u;
            mod.sharedGenericCallDeps.push_back(HirSharedGenericCallDep{p.moduleName, p.templateKey, callee.exportSymbolKey, p.logicalTypeArgs, callee.sigHash, bhash});
        } else if (m_types.isValid(p.sharedCanonType) && p.typeDecl != nullptr) {
            uint64_t lhash = m_structs.contains(p.sharedCanonType) ? computeTypeLayoutHash(p.sharedCanonType) : 0u;
            uint64_t bhash = bodyFingerprint(*p.typeDecl);
            mod.sharedGenericCallDeps.push_back(HirSharedGenericCallDep{p.moduleName, p.templateKey, m_types.get(p.sharedCanonType).mangleName, p.logicalTypeArgs, lhash, bhash});
        }
    }
    auto sortAndUniqueSharedDeps = [](std::vector<HirSharedGenericCallDep>& vec) {
        auto less = [](const HirSharedGenericCallDep& a, const HirSharedGenericCallDep& b) {
            return std::tie(a.moduleName, a.templateKey, a.exportSymbolKey, a.logicalTypeArgs) < std::tie(b.moduleName, b.templateKey, b.exportSymbolKey, b.logicalTypeArgs);
        };
        auto eq = [](const HirSharedGenericCallDep& a, const HirSharedGenericCallDep& b) {
            return std::tie(a.moduleName, a.templateKey, a.exportSymbolKey, a.logicalTypeArgs) == std::tie(b.moduleName, b.templateKey, b.exportSymbolKey, b.logicalTypeArgs);
        };
        std::sort(vec.begin(), vec.end(), less);
        vec.erase(std::unique(vec.begin(), vec.end(), eq), vec.end());
    };
    auto sortAndUniqueSpecDeps = [](std::vector<HirSpecializedGenericDep>& vec) {
        auto less = [](const HirSpecializedGenericDep& a, const HirSpecializedGenericDep& b) {
            return std::tie(a.moduleName, a.templateKey, a.isTypeSpecialization, a.logicalTypeArgs) < std::tie(b.moduleName, b.templateKey, b.isTypeSpecialization, b.logicalTypeArgs);
        };
        auto eq = [](const HirSpecializedGenericDep& a, const HirSpecializedGenericDep& b) {
            return std::tie(a.moduleName, a.templateKey, a.isTypeSpecialization, a.logicalTypeArgs) == std::tie(b.moduleName, b.templateKey, b.isTypeSpecialization, b.logicalTypeArgs);
        };
        std::sort(vec.begin(), vec.end(), less);
        vec.erase(std::unique(vec.begin(), vec.end(), eq), vec.end());
    };
    auto sortAndUniqueEmbeddedDeps = [](std::vector<HirEmbeddedBodyDep>& vec) {
        auto less = [](const HirEmbeddedBodyDep& a, const HirEmbeddedBodyDep& b) { return std::tie(a.kind, a.moduleName, a.contractKey) < std::tie(b.kind, b.moduleName, b.contractKey); };
        auto eq = [](const HirEmbeddedBodyDep& a, const HirEmbeddedBodyDep& b) { return std::tie(a.kind, a.moduleName, a.contractKey) == std::tie(b.kind, b.moduleName, b.contractKey); };
        std::sort(vec.begin(), vec.end(), less);
        vec.erase(std::unique(vec.begin(), vec.end(), eq), vec.end());
    };

    for (const auto& [fullKey, decl] : m_importFunctions) {
        auto bar = fullKey.find('|');
        if (bar != std::string::npos && decl != nullptr) {
            mod.embeddedBodyDeps.push_back(HirEmbeddedBodyDep{HirEmbeddedBodyDep::Kind::InlineFunc, fullKey.substr(0, bar), fullKey.substr(bar + 1), bodyFingerprint(*decl)});
        }
    }
    for (const auto& [fullKey, expr] : m_importDefaults) {
        auto bar = fullKey.find('|');
        if (bar != std::string::npos && expr != nullptr) {
            mod.embeddedBodyDeps.push_back(HirEmbeddedBodyDep{HirEmbeddedBodyDep::Kind::DefaultArg, fullKey.substr(0, bar), fullKey.substr(bar + 1), defaultFingerprint(*expr)});
        }
    }
    for (const auto& [fullKey, dep] : m_recordedConstDeps) {
        (void)fullKey;
        mod.embeddedBodyDeps.push_back(dep);
    }

    sortAndUniqueSharedDeps(mod.sharedGenericCallDeps);
    sortAndUniqueSpecDeps(mod.specializedGenericDeps);
    sortAndUniqueEmbeddedDeps(mod.embeddedBodyDeps);

    for (const auto& d : mod.sharedGenericCallDeps) {
        if (d.bodyHash != 0u) {
            m_recordedBodyContracts[d.moduleName + "|" + d.templateKey] = d.bodyHash;
        }
    }
    for (const auto& d : mod.specializedGenericDeps) {
        if (d.bodyHash != 0u) {
            m_recordedBodyContracts[d.moduleName + "|" + d.templateKey] = d.bodyHash;
        }
    }
    for (const auto& d : mod.embeddedBodyDeps) {
        if (d.hash != 0u) {
            m_recordedBodyContracts[d.moduleName + "|" + d.contractKey] = d.hash;
        }
    }
    for (const auto& [fullKey, hash] : m_recordedBodyContracts) {
        auto bar = fullKey.find('|');
        if (bar != std::string::npos) {
            std::string depMod = fullKey.substr(0, bar);
            std::string bkey = fullKey.substr(bar + 1);
            mod.importedBodyContracts.push_back(HirContractEntry{depMod, bkey, hash});
            usedDepModules.insert(depMod);
        }
    }

    // 6. 依赖模块列表（保持拓扑序）
    mod.requiredDepModules.clear();
    for (const auto& d : m_depModuleOrder) {
        if (usedDepModules.count(d) > 0 && d != m_moduleName) {
            mod.requiredDepModules.push_back(d);
        }
    }

    // 7. 只读宿主类型契约与 @Native 需求签名表（M6.2a：仅导出本模块 public 非泛型类型，绝不泄露非 public 类型字段）
    std::unordered_map<TypeId, uint32_t> structFlagsMemo;
    std::unordered_set<TypeId> structFlagsVisiting;
    auto computeStructHostFlags = [&](auto&& self, TypeId structTid) -> uint32_t {
        TypeId canon = m_types.canonicalOf(structTid);
        if (auto mit = structFlagsMemo.find(canon); mit != structFlagsMemo.end()) {
            return mit->second;
        }
        if (!structFlagsVisiting.insert(canon).second) {
            return HOST_TYPE_FLAG_HAS_NON_POD_FIELD;
        }
        const TypeInfo& ti = m_types.get(canon);
        uint32_t flags = 0u;
        if (ti.hasRefs || ti.hasConditionalRefs) {
            flags |= HOST_TYPE_FLAG_HAS_GC_REFS;
        }
        auto sit = m_structs.find(canon);
        if (sit == m_structs.end() || sit->second.astDecl == nullptr) {
            structFlagsVisiting.erase(canon);
            flags |= HOST_TYPE_FLAG_HAS_NON_POD_FIELD;
            structFlagsMemo[canon] = flags;
            return flags;
        }
        const auto& meta = sit->second;
        const auto& st = *meta.astDecl;
        if (!st.initBlocks.empty() || st.hasStrippedInitBlock) {
            flags |= HOST_TYPE_FLAG_HAS_INIT_BLOCK;
        }
        for (const auto& pp : st.primaryParams) {
            if (pp.defaultValue != nullptr) {
                flags |= HOST_TYPE_FLAG_HAS_FIELD_DEFAULTS;
            }
        }
        for (const auto& bf : st.bodyFields) {
            if (bf.isConst || bf.hasReceiver) {
                continue;
            }
            auto pit = meta.props.find(bf.name);
            if (pit != meta.props.end() && pit->second.hasBackingField && (bf.initExpr != nullptr || bf.hasStrippedDefault)) {
                flags |= HOST_TYPE_FLAG_HAS_FIELD_DEFAULTS;
            }
        }
        if (!st.hasPrimaryCtor || meta.primaryCtorFuncId == INVALID_LIR_ID || m_funcSigs[meta.primaryCtorFuncId].visibility != AstVisibility::Public || st.primaryParams.size() != ti.fields.size()) {
            flags |= HOST_TYPE_FLAG_HAS_NON_PUBLIC_CTOR;
        } else {
            for (const auto& pp : st.primaryParams) {
                if (!pp.hasValVar) {
                    flags |= HOST_TYPE_FLAG_HAS_NON_PUBLIC_CTOR;
                    break;
                }
            }
        }

        size_t publicStoredCount = 0u;
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit == meta.props.end()) {
                continue;
            }
            const auto& pm = pit->second;
            if (pm.isConst) {
                continue;
            }
            if (pm.isDelegated || ((pm.hasCustomGetter || pm.hasCustomSetter) && pm.hasBackingField)) {
                flags |= HOST_TYPE_FLAG_HAS_CUSTOM_ACCESSORS;
                continue;
            }
            if (!pm.hasBackingField) {
                continue;
            }
            if (pm.visibility != AstVisibility::Public || (!pm.isVal && pm.setterVisibility != AstVisibility::Public)) {
                flags |= HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS;
            } else {
                ++publicStoredCount;
            }
        }
        if (!meta.captures.empty() || publicStoredCount != ti.fields.size()) {
            flags |= HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS;
        }

        auto isPodFieldType = [&](auto&& selfType, TypeId ft) -> bool {
            if (!m_types.isValid(ft)) {
                return false;
            }
            TypeId fc = m_types.canonicalOf(ft);
            const TypeInfo& fti = m_types.get(fc);
            switch (fti.kind) {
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
            case TypeKind::Nullable:
                return fti.isNullableValue && selfType(selfType, fti.elemType);
            case TypeKind::InlineArray:
                return selfType(selfType, fti.elemType);
            case TypeKind::Enum:
                return !fti.isPayloadEnum && isPublicHostContractNominalType(fc);
            case TypeKind::Struct:
                return isPublicHostContractNominalType(fc) && (self(self, fc) & HOST_TYPE_FLAG_POD_VALUE) != 0u;
            default:
                return false;
            }
        };
        for (const auto& f : ti.fields) {
            if (!isPodFieldType(isPodFieldType, f.type)) {
                flags |= HOST_TYPE_FLAG_HAS_NON_POD_FIELD;
                break;
            }
        }

        const uint32_t disqualifiers = HOST_TYPE_FLAG_HAS_GC_REFS | HOST_TYPE_FLAG_HAS_INIT_BLOCK | HOST_TYPE_FLAG_HAS_FIELD_DEFAULTS | HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS | HOST_TYPE_FLAG_HAS_NON_PUBLIC_CTOR |
                                       HOST_TYPE_FLAG_HAS_CUSTOM_ACCESSORS | HOST_TYPE_FLAG_HAS_NON_POD_FIELD;
        if ((flags & disqualifiers) == 0u) {
            flags |= HOST_TYPE_FLAG_POD_VALUE;
        }
        structFlagsVisiting.erase(canon);
        structFlagsMemo[canon] = flags;
        return flags;
    };

    auto ensureExportedFuncKey = [&](uint32_t fid) -> std::string {
        if (fid == INVALID_LIR_ID || fid >= m_funcSigs.size() || fid >= mod.functions.size()) {
            return {};
        }
        const auto& fs = m_funcSigs[fid];
        auto& hf = mod.functions[fid];
        if (fs.isInline || fs.isDep) {
            return {};
        }
        if (!hf.isExported) {
            hf.isExported = true;
            hf.exportSymbolKey = computeFuncExportSymbolKey(fs);
            hf.sigHash = computeFuncSigHash(fs);
        } else if (hf.exportSymbolKey.empty()) {
            hf.exportSymbolKey = computeFuncExportSymbolKey(fs);
        }
        return hf.exportSymbolKey;
    };

    std::unordered_map<TypeId, TypeId> pureValueArrayMap;
    std::unordered_set<std::string> seenValueArraySigs;
    const auto& allTypesSnap = m_types.allTypes();
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypesSnap.size()); ++tid) {
        const TypeInfo& ati = m_types.get(tid);
        if (ati.kind != TypeKind::Class || !ati.isBuiltinArray || ati.canonicalTypeId != INVALID_TYPE_ID || !m_types.isValid(ati.elemType)) {
            continue;
        }
        TypeId canonElem = m_types.canonicalOf(ati.elemType);
        const TypeInfo& eti = m_types.get(canonElem);
        if (m_types.isReference(canonElem) || eti.hasRefs || eti.hasConditionalRefs || eti.isLocal || eti.isAnonymous) {
            continue;
        }
        if (eti.kind == TypeKind::Unit || eti.kind == TypeKind::Nothing || eti.kind == TypeKind::NullableNothing || eti.kind == TypeKind::Invalid || eti.kind == TypeKind::TypeWitness) {
            continue;
        }
        std::string elemSig = m_types.hostTypeSigOf(canonElem);
        if (elemSig.empty() || elemSig == "?") {
            continue;
        }
        pureValueArrayMap.emplace(canonElem, tid);
        if (seenValueArraySigs.insert(elemSig).second) {
            mod.valueArrayDescs.push_back(HostValueArrayDesc{std::move(elemSig), tid});
        }
    }

    std::unordered_set<std::string> seenHostTypes;
    for (TypeId tid : m_typeOrder) {
        TypeId canon = m_types.canonicalOf(tid);
        auto sit = m_structs.find(canon);
        if (sit == m_structs.end() || sit->second.isDep || (!sit->second.ownerModule.empty() && sit->second.ownerModule != m_moduleName)) {
            continue;
        }
        if (!isPublicHostContractNominalType(canon)) {
            continue;
        }
        const auto& meta = sit->second;
        const TypeInfo& ti = m_types.get(canon);
        std::string qname = m_types.hostTypeSigOf(canon);
        if (!seenHostTypes.insert(qname).second) {
            continue;
        }

        HostTypeContract hc;
        hc.qualifiedName = qname;
        hc.typeId = ti.typeHash;
        hc.layoutHash = computeTypeLayoutHash(canon);
        hc.typeIdInModule = canon;
        if (ti.kind == TypeKind::Struct) {
            hc.kind = HostContractTypeKind::Struct;
            hc.size = ti.size;
            hc.align = std::max<uint32_t>(1u, ti.align);
            hc.flags = computeStructHostFlags(computeStructHostFlags, canon);
            if ((hc.flags & HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS) == 0u) {
                for (const auto& f : ti.fields) {
                    const TypeInfo& fInfo = m_types.get(f.type);
                    HostFieldContract fc;
                    fc.name = f.name;
                    fc.typeSig = m_types.hostTypeSigOf(f.type);
                    fc.offset = f.offset;
                    fc.size = fInfo.size;
                    fc.align = std::max<uint32_t>(1u, fInfo.align);
                    fc.isMutable = !f.isVal;
                    hc.fields.push_back(std::move(fc));
                }
            }
        } else if (ti.kind == TypeKind::Enum) {
            hc.kind = HostContractTypeKind::Enum;
            hc.size = ti.size;
            hc.align = std::max<uint32_t>(1u, ti.align);
            hc.enumPayloadOffset = ti.isPayloadEnum ? ti.enumUnionOffset : 0u;
            if (ti.hasRefs || ti.hasConditionalRefs) {
                hc.flags |= HOST_TYPE_FLAG_HAS_GC_REFS;
            }
            if (!ti.isPayloadEnum) {
                hc.flags |= HOST_TYPE_FLAG_POD_VALUE;
            }
            for (const auto& ev : ti.enumVariants) {
                HostEnumVariantContract vc;
                vc.name = ev.name;
                vc.ordinal = ev.ordinal;
                for (const auto& vf : ev.fields) {
                    const TypeInfo& vfInfo = m_types.get(vf.type);
                    HostFieldContract fc;
                    fc.name = vf.name;
                    fc.typeSig = m_types.hostTypeSigOf(vf.type);
                    fc.offset = vf.offsetInEnum;
                    fc.size = vfInfo.size;
                    fc.align = std::max<uint32_t>(1u, vfInfo.align);
                    fc.isMutable = false;
                    vc.payloadFields.push_back(std::move(fc));
                }
                hc.variants.push_back(std::move(vc));
            }
        } else if (ti.kind == TypeKind::Class) {
            hc.kind = HostContractTypeKind::Class;
            hc.size = ti.size;
            hc.align = std::max<uint32_t>(1u, ti.align);
            hc.flags = HOST_TYPE_FLAG_HAS_GC_REFS;
        } else {
            continue;
        }

        if ((hc.flags & HOST_TYPE_FLAG_POD_VALUE) != 0u) {
            if (auto ait = pureValueArrayMap.find(canon); ait != pureValueArrayMap.end()) {
                hc.valueArrayTypeId = ait->second;
            }
        }

        // 收集 public 构造器（仅 struct / class）
        if (hc.kind == HostContractTypeKind::Struct || hc.kind == HostContractTypeKind::Class) {
            auto appendCtorIfPublic = [&](uint32_t cid) {
                if (cid == INVALID_LIR_ID || cid >= m_funcSigs.size()) {
                    return;
                }
                const auto& csig = m_funcSigs[cid];
                if (csig.visibility != AstVisibility::Public || csig.isSingletonInit) {
                    return;
                }
                HostCtorContract cc;
                cc.paramTypeSigs.reserve(csig.paramTypes.size());
                for (TypeId pt : csig.paramTypes) {
                    cc.paramTypeSigs.push_back(m_types.hostTypeSigOf(pt));
                }
                cc.exportSymbolKey = ensureExportedFuncKey(cid);
                cc.hasHiddenContext = (cid < mod.functions.size() && mod.functions[cid].params.size() != csig.paramTypes.size());
                hc.ctors.push_back(std::move(cc));
            };
            appendCtorIfPublic(meta.primaryCtorFuncId);
            for (uint32_t scid : meta.secondaryCtorFuncIds) {
                appendCtorIfPublic(scid);
            }
        }

        // 收集 public 属性（不含 const val）
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit == meta.props.end()) {
                continue;
            }
            const auto& pm = pit->second;
            if (pm.isConst || pm.visibility != AstVisibility::Public) {
                continue;
            }
            HostPropContract pc;
            pc.name = pname;
            pc.typeSig = m_types.hostTypeSigOf(pm.type);
            pc.hasPublicSetter = (!pm.isVal && pm.setterVisibility == AstVisibility::Public);
            uint32_t gfid = (pm.getterFuncId != INVALID_LIR_ID) ? pm.getterFuncId : pm.hostGetterFuncId;
            uint32_t sfid = pc.hasPublicSetter ? ((pm.setterFuncId != INVALID_LIR_ID) ? pm.setterFuncId : pm.hostSetterFuncId) : INVALID_LIR_ID;
            pc.getterSymbolKey = ensureExportedFuncKey(gfid);
            pc.setterSymbolKey = ensureExportedFuncKey(sfid);
            pc.getterHasHiddenContext = (gfid != INVALID_LIR_ID && gfid < mod.functions.size() && mod.functions[gfid].params.size() != 1u);
            pc.setterHasHiddenContext = (sfid != INVALID_LIR_ID && sfid < mod.functions.size() && mod.functions[sfid].params.size() != 2u);
            hc.props.push_back(std::move(pc));
        }

        // 收集按声明顺序排列的 public 非泛型非内联方法（含类委托转发方法与继承的同模块接口默认方法）
        std::vector<std::pair<uint32_t, std::string>> methodEntries;
        for (const auto& [mname, mids] : meta.methodOverloads) {
            if (mname.empty() || mname[0] == '<') {
                continue;
            }
            for (uint32_t mid : mids) {
                if (mid < m_funcSigs.size()) {
                    const auto& msig = m_funcSigs[mid];
                    bool isDelegatedOrIfaceDefault = (msig.name.find(".<delegate_") != std::string::npos) || (msig.name.size() >= 8u && msig.name.compare(msig.name.size() - 8u, 8u, "$default") == 0);
                    if ((msig.visibility == AstVisibility::Public || isDelegatedOrIfaceDefault) && !msig.isInline && !msig.isDep && !msig.isExtension && !msig.isMemberExtension) {
                        methodEntries.push_back({mid, mname});
                    }
                }
            }
        }
        std::sort(methodEntries.begin(), methodEntries.end());
        methodEntries.erase(std::unique(methodEntries.begin(), methodEntries.end()), methodEntries.end());
        for (const auto& [mid, logicalName] : methodEntries) {
            const auto& msig = m_funcSigs[mid];
            HostMethodContract mc;
            mc.name = logicalName;
            for (size_t pi = 1u; pi < msig.paramTypes.size(); ++pi) {
                mc.paramTypeSigs.push_back(m_types.hostTypeSigOf(msig.paramTypes[pi]));
            }
            mc.retTypeSig = m_types.hostTypeSigOf(msig.returnType);
            mc.isMutating = msig.isMutating;
            mc.exportSymbolKey = ensureExportedFuncKey(mid);
            mc.hasHiddenContext = (mid < mod.functions.size() && mod.functions[mid].params.size() != msig.paramTypes.size());
            hc.methods.push_back(std::move(mc));
        }

        mod.hostTypeContracts.push_back(std::move(hc));
    }

    for (TypeId tid : m_ifaceOrder) {
        TypeId canon = m_types.canonicalOf(tid);
        auto iit = m_interfaces.find(canon);
        if (iit == m_interfaces.end() || iit->second.isDep || (!iit->second.ownerModule.empty() && iit->second.ownerModule != m_moduleName)) {
            continue;
        }
        if (!isPublicHostContractNominalType(canon)) {
            continue;
        }
        const auto& im = iit->second;
        const TypeInfo& ti = m_types.get(canon);
        std::string qname = m_types.hostTypeSigOf(canon);
        if (!seenHostTypes.insert(qname).second) {
            continue;
        }
        HostTypeContract hc;
        hc.qualifiedName = qname;
        hc.kind = HostContractTypeKind::Interface;
        hc.flags = HOST_TYPE_FLAG_HAS_GC_REFS;
        hc.typeId = ti.typeHash;
        hc.size = ti.size;
        hc.align = std::max<uint32_t>(1u, ti.align);
        hc.layoutHash = 0u;
        for (const auto& pname : im.propOrder) {
            auto pit = im.abstractProps.find(pname);
            if (pit == im.abstractProps.end()) {
                continue;
            }
            const auto& pm = pit->second;
            HostPropContract pc;
            pc.name = pname;
            pc.typeSig = m_types.hostTypeSigOf(pm.type);
            pc.hasPublicSetter = !pm.isVal;
            hc.props.push_back(std::move(pc));
        }
        for (const auto& m : im.abstractMethods) {
            HostMethodContract mc;
            mc.name = m.name;
            for (TypeId pt : m.paramTypes) {
                mc.paramTypeSigs.push_back(m_types.hostTypeSigOf(pt));
            }
            mc.retTypeSig = m_types.hostTypeSigOf(m.returnType);
            mc.isMutating = false;
            hc.methods.push_back(std::move(mc));
        }
        mod.hostTypeContracts.push_back(std::move(hc));
    }

    // 8. 收集本模块所有 @Native 函数的强类型签名契约（与后端 native 索引表顺序一致）
    std::unordered_set<std::string> seenNativeNames;
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& hf = mod.functions[fi];
        if (hf.isBuiltin || !hf.isNative || hf.isImported) {
            continue;
        }
        if (!seenNativeNames.insert(hf.nativeName).second) {
            continue;
        }
        HostNativeReq req;
        req.name = hf.nativeName;
        req.isVal = false;
        req.paramTypeSigs.reserve(hf.params.size());
        for (const auto& p : hf.params) {
            req.paramTypeSigs.push_back(m_types.hostTypeSigOf(p.type));
        }
        req.retTypeSig = m_types.hostTypeSigOf(hf.returnType);
        mod.nativeRequirements.push_back(std::move(req));
    }
    for (const auto& hg : mod.globals) {
        if (!hg.isNative) {
            continue;
        }
        if (!seenNativeNames.insert(hg.nativeName).second) {
            continue;
        }
        HostNativeReq req;
        req.name = hg.nativeName;
        req.isVal = true;
        req.retTypeSig = m_types.hostTypeSigOf(hg.type);
        mod.nativeRequirements.push_back(std::move(req));
    }

    // 9. 收集本模块所有非泛型顶层函数的宿主解析与契约元数据（B8-7）
    for (size_t fi = 0; fi < m_funcSigs.size() && fi < mod.functions.size(); ++fi) {
        const auto& sig = m_funcSigs[fi];
        const auto& hf = mod.functions[fi];
        if (sig.isBuiltin || sig.isPrelude || sig.isDep || sig.isNative || sig.isExternal || sig.isSyntheticExportHelper || sig.isTestEntry || sig.isInline) {
            continue;
        }
        if (!sig.ownerModule.empty() && sig.ownerModule != m_moduleName) {
            continue;
        }
        if (sig.astDecl == nullptr || !sig.astDecl->typeParams.empty()) {
            continue;
        }
        if (m_types.isValid(sig.ownerStructType) || sig.isStructMethod || sig.isClassMethod || sig.isCtor || sig.isSingletonInit || sig.isExtension || sig.isMemberExtension || hf.isClosureEntry) {
            continue;
        }
        HostExportFuncContract he;
        std::string effNs = sig.ownerNamespace.empty() ? m_moduleName : sig.ownerNamespace;
        he.isRootNs = (effNs == m_moduleName);
        he.shortName = sig.name;
        he.qualifiedName = effNs + "." + sig.name;
        if (sig.visibility == AstVisibility::Public) {
            he.visibility = 0u;
        } else if (sig.visibility == AstVisibility::Internal) {
            he.visibility = 1u;
        } else {
            he.visibility = 2u;
        }
        he.hasHiddenContext = (hf.params.size() != sig.paramTypes.size());
        he.paramTypeSigs.reserve(sig.paramTypes.size());
        for (TypeId pt : sig.paramTypes) {
            he.paramTypeSigs.push_back(m_types.hostTypeSigOf(pt));
        }
        he.retTypeSig = m_types.hostTypeSigOf(sig.returnType);
        if (he.visibility == 0u && !he.hasHiddenContext) {
            he.exportSymbolKey = ensureExportedFuncKey(static_cast<uint32_t>(fi));
            he.sigHash = mod.functions[fi].sigHash;
        } else {
            he.exportSymbolKey.clear();
            he.sigHash = (hf.sigHash != 0u) ? hf.sigHash : computeFuncSigHash(sig);
        }
        mod.hostExportFuncs.push_back(std::move(he));
    }
}

std::unique_ptr<HirExpr> TypeChecker::buildArrayAllocHir(TypeId arrTid, std::unique_ptr<HirExpr> sizeHir, const SourceLoc& loc) {
    TypeId canonArr = m_types.canonicalOf(arrTid);
    auto sit = m_structs.find(canonArr);
    if (sit != m_structs.end() && sit->second.isDep && sit->second.ownerModule == "std" && m_moduleName != "std") {
        uint32_t allocFnId = INVALID_LIR_ID;
        if (auto oit = m_funcOverloads.find("_allocRefArray"); oit != m_funcOverloads.end()) {
            for (uint32_t cid : oit->second) {
                const auto& sig = m_funcSigs[cid];
                if (sig.ownerModule == "std" && sig.paramTypes.size() == 1u) {
                    allocFnId = cid;
                    break;
                }
            }
        }
        if (allocFnId != INVALID_LIR_ID) {
            recordImportedTypeContract(arrTid);
            auto call = std::make_unique<HirExpr>();
            call->kind = HirExpr::Kind::Call;
            call->loc = loc;
            call->symbolId = allocFnId;
            call->type = m_funcSigs[allocFnId].returnType;
            call->callArgs.push_back(HirCallArgInit{0u, std::move(sizeHir)});
            return wrapUncheckedRefCastIfNeeded(std::move(call), arrTid);
        }
    }
    auto alloc = std::make_unique<HirExpr>();
    alloc->kind = HirExpr::Kind::RawArrayAlloc;
    alloc->loc = loc;
    alloc->type = arrTid;
    alloc->operand = std::move(sizeHir);
    return alloc;
}

std::unique_ptr<HirExpr> TypeChecker::buildCompactArrayFromElems(TypeId elemType, const std::vector<AstCallArgView>& varargViews, bool returnArrayType, const SourceLoc& callLoc) {
    auto makeErr = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = callLoc;
        err->type = m_types.invalidType();
        return err;
    };
    if (!m_types.isValid(elemType) || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
        diagError(m_currentFile, callLoc, "cannot instantiate 'Array' with invalid element type");
        return makeErr();
    }
    TypeId arrTid = instantiateGenericType("Array", {elemType}, callLoc, m_currentFile);
    if (!m_types.isValid(arrTid)) {
        diagError(m_currentFile, callLoc, "Array requires standard library 'Array<T>'");
        return makeErr();
    }
    TypeId listIfaceTid = instantiateGenericType("List", {elemType}, callLoc, m_currentFile);
    TypeId retType = returnArrayType ? arrTid : (m_types.isValid(listIfaceTid) ? listIfaceTid : arrTid);

    auto makeIntLit = [&](uint64_t val, const SourceLoc& loc) {
        auto e = std::make_unique<HirExpr>();
        e->kind = HirExpr::Kind::IntLit;
        e->loc = loc;
        e->type = m_types.intType();
        e->rawIntBits = val;
        return e;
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
    auto makeAddInt = [&](std::unique_ptr<HirExpr> lhs, std::unique_ptr<HirExpr> rhs, const SourceLoc& loc) {
        auto e = std::make_unique<HirExpr>();
        e->kind = HirExpr::Kind::Binary;
        e->loc = loc;
        e->binaryOp = HirBinaryOp::Add;
        e->type = m_types.intType();
        e->lhs = std::move(lhs);
        e->rhs = std::move(rhs);
        return e;
    };
    auto makeArrayStoreStmt = [&](uint32_t arrLocal, std::unique_ptr<HirExpr> idxExpr, std::unique_ptr<HirExpr> valExpr, const SourceLoc& loc) {
        auto st = std::make_unique<HirStmt>();
        st->kind = HirStmt::Kind::Assign;
        st->loc = loc;
        st->assignOp = AssignOp::Assign;
        st->lvalue.rootKind = HirLValue::RootKind::Local;
        st->lvalue.rootId = arrLocal;
        st->lvalue.rootType = arrTid;
        HirLValueStep step;
        step.kind = HirLValueStep::Kind::RawArrayIndex;
        step.loc = loc;
        step.indexExpr = std::move(idxExpr);
        step.resultType = elemType;
        st->lvalue.steps.push_back(std::move(step));
        valExpr = coerceExprToType(std::move(valExpr), elemType, loc, nullptr);
        st->value = std::move(valExpr);
        return st;
    };

    if (varargViews.empty()) {
        auto alloc = buildArrayAllocHir(arrTid, makeIntLit(0ULL, callLoc), callLoc);
        return coerceExprToType(std::move(alloc), retType, callLoc, nullptr);
    }

    struct PackedItem {
        enum class Kind {
            Single,
            InlineSpread,
            SizedSpread,
            IterSpread
        };
        Kind kind = Kind::Single;
        SourceLoc loc;
        std::unique_ptr<HirExpr> expr;
        TypeId spType = INVALID_TYPE_ID;
        uint32_t inlineLen = 0;
        bool isBuiltinArr = false;
        OperatorMatch getOp;
        OperatorMatch iterOp;
        OperatorMatch hasNextOp;
        OperatorMatch nextOp;
    };
    std::vector<PackedItem> items;
    items.reserve(varargViews.size());
    bool hasSizedSpread = false;
    bool hasDynamicIterable = false;
    uint64_t staticTotal = 0ULL;

    for (const auto& av : varargViews) {
        if (!av.isSpread) {
            auto argHir = checkExpr(*av.value, elemType, false);
            if (m_types.isValid(elemType) && m_types.isValid(argHir->type) && !m_types.isSubtype(argHir->type, elemType) && argHir->type != m_types.nothingType()) {
                diagError(m_currentFile, av.loc, "element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(argHir->type) + "'");
            }
            PackedItem it;
            it.kind = PackedItem::Kind::Single;
            it.loc = av.loc;
            it.expr = coerceExprToType(std::move(argHir), elemType, av.loc, nullptr);
            items.push_back(std::move(it));
            staticTotal += 1ULL;
            continue;
        }
        auto spreadHir = checkExpr(*av.value, INVALID_TYPE_ID, false);
        TypeId spType = spreadHir->type;
        if (!m_types.isValid(spType)) {
            continue;
        }
        const TypeInfo& spInfo = m_types.get(spType);
        if (spInfo.kind == TypeKind::InlineArray) {
            if (!m_types.isSubtype(spInfo.elemType, elemType)) {
                diagError(m_currentFile, av.loc, "spread InlineArray element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(spInfo.elemType) + "'");
                continue;
            }
            PackedItem it;
            it.kind = PackedItem::Kind::InlineSpread;
            it.loc = av.loc;
            it.expr = std::move(spreadHir);
            it.spType = spType;
            it.inlineLen = spInfo.arrayLen;
            items.push_back(std::move(it));
            staticTotal += spInfo.arrayLen;
            continue;
        }
        if (spInfo.kind == TypeKind::Class && spInfo.isBuiltinArray) {
            TypeId arrElem = m_types.builtinArrayElemType(spType);
            if (!m_types.isSubtype(arrElem, elemType)) {
                diagError(m_currentFile, av.loc, "spread Array element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(arrElem) + "'");
                continue;
            }
            PackedItem it;
            it.kind = PackedItem::Kind::SizedSpread;
            it.loc = av.loc;
            it.expr = std::move(spreadHir);
            it.spType = spType;
            it.isBuiltinArr = true;
            hasSizedSpread = true;
            items.push_back(std::move(it));
            continue;
        }
        bool isSliceSpread = (spInfo.kind == TypeKind::Struct && (spInfo.genericBaseName == "Slice" || spInfo.genericBaseName == "MutableSlice") && !spInfo.genericDisplayArgs.empty());
        if ((m_types.isValid(listIfaceTid) && m_types.isSubtype(spType, listIfaceTid)) || isSliceSpread) {
            if (isSliceSpread && !m_types.isSubtype(spInfo.genericDisplayArgs[0], elemType)) {
                diagError(m_currentFile, av.loc, "spread " + spInfo.genericBaseName + " element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(spInfo.genericDisplayArgs[0]) + "'");
                continue;
            }
            auto getOp = lookupOperatorMethod(spType, "get", {m_types.intType()}, false);
            if (getOp.found) {
                PackedItem it;
                it.kind = PackedItem::Kind::SizedSpread;
                it.loc = av.loc;
                it.expr = std::move(spreadHir);
                it.spType = spType;
                it.getOp = std::move(getOp);
                hasSizedSpread = true;
                items.push_back(std::move(it));
                continue;
            }
        }
        auto iterOp = lookupOperatorMethod(spType, "iterator", {}, false);
        if (iterOp.found && m_types.isValid(iterOp.returnType)) {
            TypeId itType = iterOp.returnType;
            auto hasNextOp = lookupOperatorMethod(itType, "hasNext", {}, false);
            auto nextOp = lookupOperatorMethod(itType, "next", {}, true);
            if (hasNextOp.found && hasNextOp.returnType == m_types.booleanType() && nextOp.found && m_types.isSubtype(nextOp.returnType, elemType)) {
                PackedItem it;
                it.kind = PackedItem::Kind::IterSpread;
                it.loc = av.loc;
                it.expr = std::move(spreadHir);
                it.spType = spType;
                it.iterOp = std::move(iterOp);
                it.hasNextOp = std::move(hasNextOp);
                it.nextOp = std::move(nextOp);
                hasDynamicIterable = true;
                items.push_back(std::move(it));
                continue;
            }
        }
        diagError(m_currentFile, av.loc, "spread operand of type '" + m_types.nameOf(spType) + "' is not an iterable or array of '" + m_types.nameOf(elemType) + "'");
    }

    auto blk = std::make_unique<HirExpr>();
    blk->kind = HirExpr::Kind::Block;
    blk->loc = callLoc;
    blk->type = retType;

    auto emitSizedGet = [&](const PackedItem& it, uint32_t spLocal, uint32_t idxLocal) -> std::unique_ptr<HirExpr> {
        if (it.kind == PackedItem::Kind::InlineSpread) {
            auto acc = std::make_unique<HirExpr>();
            acc->kind = HirExpr::Kind::IndexAccess;
            acc->loc = it.loc;
            acc->type = m_types.get(it.spType).elemType;
            acc->object = makeLocalRef(spLocal, it.spType, it.loc);
            acc->indexExpr = makeLocalRef(idxLocal, m_types.intType(), it.loc);
            return acc;
        }
        if (it.isBuiltinArr) {
            TypeId physElem = m_types.get(it.spType).elemType;
            TypeId logElem = m_types.builtinArrayElemType(it.spType);
            auto acc = std::make_unique<HirExpr>();
            acc->kind = HirExpr::Kind::RawArrayGet;
            acc->loc = it.loc;
            acc->type = physElem;
            acc->object = makeLocalRef(spLocal, it.spType, it.loc);
            acc->indexExpr = makeLocalRef(idxLocal, m_types.intType(), it.loc);
            return wrapUncheckedRefCastIfNeeded(std::move(acc), logElem);
        }
        auto getCall = std::make_unique<HirExpr>();
        getCall->loc = it.loc;
        getCall->type = elemType;
        if (it.getOp.isVirtual) {
            getCall->kind = HirExpr::Kind::VirtualCall;
            getCall->vcallIfaceHash = it.getOp.ifaceHash;
            getCall->vcallSlotIdx = it.getOp.slotIdx;
            getCall->object = makeLocalRef(spLocal, it.spType, it.loc);
            getCall->callArgs.push_back(HirCallArgInit{0u, makeLocalRef(idxLocal, m_types.intType(), it.loc)});
        } else {
            getCall->kind = HirExpr::Kind::MethodCall;
            getCall->symbolId = it.getOp.funcId;
            getCall->object = makeLocalRef(spLocal, it.spType, it.loc);
            getCall->callArgs.push_back(HirCallArgInit{1u, makeLocalRef(idxLocal, m_types.intType(), it.loc)});
        }
        return getCall;
    };

    auto emitSizedSize = [&](const PackedItem& it, uint32_t spLocal) -> std::unique_ptr<HirExpr> {
        if (it.kind == PackedItem::Kind::InlineSpread) {
            return makeIntLit(it.inlineLen, it.loc);
        }
        if (it.isBuiltinArr) {
            auto rlen = std::make_unique<HirExpr>();
            rlen->kind = HirExpr::Kind::RawArrayLen;
            rlen->loc = it.loc;
            rlen->type = m_types.intType();
            rlen->object = makeLocalRef(spLocal, it.spType, it.loc);
            return rlen;
        }
        return checkMemberAccessOnExpr(it.loc, "size", makeLocalRef(spLocal, it.spType, it.loc));
    };

    if (!hasDynamicIterable && !hasSizedSpread) {
        // 静态定长快路径：仅 1 次紧凑 Array<T> 分配，零扩容、零迭代器开销
        uint32_t arrLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(arrLocal, "__vararg_arr", arrTid, true, buildArrayAllocHir(arrTid, makeIntLit(staticTotal, callLoc), callLoc), callLoc));
        uint64_t constOff = 0ULL;
        for (auto& it : items) {
            if (it.kind == PackedItem::Kind::Single) {
                blk->stmts.push_back(makeArrayStoreStmt(arrLocal, makeIntLit(constOff, it.loc), std::move(it.expr), it.loc));
                constOff += 1ULL;
            } else {
                uint32_t spLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(spLocal, "__sp_arr", it.spType, true, std::move(it.expr), it.loc));
                uint32_t idxLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(idxLocal, "__sp_i", m_types.intType(), false, makeIntLit(0ULL, it.loc), it.loc));
                auto cond = std::make_unique<HirExpr>();
                cond->kind = HirExpr::Kind::Binary;
                cond->loc = it.loc;
                cond->binaryOp = HirBinaryOp::Lt;
                cond->type = m_types.booleanType();
                cond->lhs = makeLocalRef(idxLocal, m_types.intType(), it.loc);
                cond->rhs = makeIntLit(it.inlineLen, it.loc);

                auto loopBody = std::make_unique<HirExpr>();
                loopBody->kind = HirExpr::Kind::Block;
                loopBody->loc = it.loc;
                loopBody->type = m_types.unitType();
                auto dstIdx = (constOff == 0ULL) ? makeLocalRef(idxLocal, m_types.intType(), it.loc) : makeAddInt(makeIntLit(constOff, it.loc), makeLocalRef(idxLocal, m_types.intType(), it.loc), it.loc);
                loopBody->stmts.push_back(makeArrayStoreStmt(arrLocal, std::move(dstIdx), emitSizedGet(it, spLocal, idxLocal), it.loc));

                auto incSt = std::make_unique<HirStmt>();
                incSt->kind = HirStmt::Kind::Assign;
                incSt->loc = it.loc;
                incSt->assignOp = AssignOp::Assign;
                incSt->lvalue.rootKind = HirLValue::RootKind::Local;
                incSt->lvalue.rootId = idxLocal;
                incSt->lvalue.rootType = m_types.intType();
                incSt->value = makeAddInt(makeLocalRef(idxLocal, m_types.intType(), it.loc), makeIntLit(1ULL, it.loc), it.loc);
                loopBody->stmts.push_back(std::move(incSt));

                auto wh = std::make_unique<HirStmt>();
                wh->kind = HirStmt::Kind::While;
                wh->loc = it.loc;
                wh->loopId = nextLoopId();
                wh->cond = std::move(cond);
                wh->body = std::move(loopBody);
                blk->stmts.push_back(std::move(wh));
                constOff += it.inlineLen;
            }
        }
        auto tailRef = makeLocalRef(arrLocal, arrTid, callLoc);
        blk->tailExpr = wrapUncheckedRefCastIfNeeded(std::move(tailRef), retType);
        return blk;
    }

    if (!hasDynamicIterable) {
        // 全部展开源均为定长或 O(1) size 的切片/列表/数组：先左到右求值并统计精确总长度，再单次分配 Array<T>
        struct EvalSlot {
            uint32_t valLocal = INVALID_LIR_ID;
            uint32_t sizeLocal = INVALID_LIR_ID;
        };
        std::vector<EvalSlot> slots(items.size());
        uint32_t totalLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(totalLocal, "__vararg_n", m_types.intType(), false, makeIntLit(staticTotal, callLoc), callLoc));
        for (size_t i = 0; i < items.size(); ++i) {
            auto& it = items[i];
            if (it.kind == PackedItem::Kind::Single) {
                slots[i].valLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(slots[i].valLocal, "__va_elem", elemType, true, std::move(it.expr), it.loc));
            } else if (it.kind == PackedItem::Kind::InlineSpread) {
                slots[i].valLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(slots[i].valLocal, "__sp_arr", it.spType, true, std::move(it.expr), it.loc));
            } else {
                slots[i].valLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(slots[i].valLocal, "__sp_src", it.spType, true, std::move(it.expr), it.loc));
                slots[i].sizeLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(slots[i].sizeLocal, "__sp_sz", m_types.intType(), true, emitSizedSize(it, slots[i].valLocal), it.loc));
                auto addN = std::make_unique<HirStmt>();
                addN->kind = HirStmt::Kind::Assign;
                addN->loc = it.loc;
                addN->assignOp = AssignOp::Assign;
                addN->lvalue.rootKind = HirLValue::RootKind::Local;
                addN->lvalue.rootId = totalLocal;
                addN->lvalue.rootType = m_types.intType();
                addN->value = makeAddInt(makeLocalRef(totalLocal, m_types.intType(), it.loc), makeLocalRef(slots[i].sizeLocal, m_types.intType(), it.loc), it.loc);
                blk->stmts.push_back(std::move(addN));
            }
        }
        uint32_t arrLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(arrLocal, "__vararg_arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(totalLocal, m_types.intType(), callLoc), callLoc), callLoc));
        uint32_t posLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(posLocal, "__vararg_pos", m_types.intType(), false, makeIntLit(0ULL, callLoc), callLoc));

        for (size_t i = 0; i < items.size(); ++i) {
            const auto& it = items[i];
            if (it.kind == PackedItem::Kind::Single) {
                blk->stmts.push_back(makeArrayStoreStmt(arrLocal, makeLocalRef(posLocal, m_types.intType(), it.loc), makeLocalRef(slots[i].valLocal, elemType, it.loc), it.loc));
                auto incPos = std::make_unique<HirStmt>();
                incPos->kind = HirStmt::Kind::Assign;
                incPos->loc = it.loc;
                incPos->assignOp = AssignOp::Assign;
                incPos->lvalue.rootKind = HirLValue::RootKind::Local;
                incPos->lvalue.rootId = posLocal;
                incPos->lvalue.rootType = m_types.intType();
                incPos->value = makeAddInt(makeLocalRef(posLocal, m_types.intType(), it.loc), makeIntLit(1ULL, it.loc), it.loc);
                blk->stmts.push_back(std::move(incPos));
            } else {
                uint32_t idxLocal = allocLocalId();
                blk->stmts.push_back(makeVarDecl(idxLocal, "__sp_i", m_types.intType(), false, makeIntLit(0ULL, it.loc), it.loc));
                auto cond = std::make_unique<HirExpr>();
                cond->kind = HirExpr::Kind::Binary;
                cond->loc = it.loc;
                cond->binaryOp = HirBinaryOp::Lt;
                cond->type = m_types.booleanType();
                cond->lhs = makeLocalRef(idxLocal, m_types.intType(), it.loc);
                cond->rhs = (it.kind == PackedItem::Kind::InlineSpread) ? makeIntLit(it.inlineLen, it.loc) : makeLocalRef(slots[i].sizeLocal, m_types.intType(), it.loc);

                auto loopBody = std::make_unique<HirExpr>();
                loopBody->kind = HirExpr::Kind::Block;
                loopBody->loc = it.loc;
                loopBody->type = m_types.unitType();
                loopBody->stmts.push_back(
                    makeArrayStoreStmt(arrLocal, makeAddInt(makeLocalRef(posLocal, m_types.intType(), it.loc), makeLocalRef(idxLocal, m_types.intType(), it.loc), it.loc), emitSizedGet(it, slots[i].valLocal, idxLocal), it.loc));

                auto incSt = std::make_unique<HirStmt>();
                incSt->kind = HirStmt::Kind::Assign;
                incSt->loc = it.loc;
                incSt->assignOp = AssignOp::Assign;
                incSt->lvalue.rootKind = HirLValue::RootKind::Local;
                incSt->lvalue.rootId = idxLocal;
                incSt->lvalue.rootType = m_types.intType();
                incSt->value = makeAddInt(makeLocalRef(idxLocal, m_types.intType(), it.loc), makeIntLit(1ULL, it.loc), it.loc);
                loopBody->stmts.push_back(std::move(incSt));

                auto wh = std::make_unique<HirStmt>();
                wh->kind = HirStmt::Kind::While;
                wh->loc = it.loc;
                wh->loopId = nextLoopId();
                wh->cond = std::move(cond);
                wh->body = std::move(loopBody);
                blk->stmts.push_back(std::move(wh));

                auto advPos = std::make_unique<HirStmt>();
                advPos->kind = HirStmt::Kind::Assign;
                advPos->loc = it.loc;
                advPos->assignOp = AssignOp::Assign;
                advPos->lvalue.rootKind = HirLValue::RootKind::Local;
                advPos->lvalue.rootId = posLocal;
                advPos->lvalue.rootType = m_types.intType();
                auto addSz = (it.kind == PackedItem::Kind::InlineSpread) ? makeIntLit(it.inlineLen, it.loc) : makeLocalRef(slots[i].sizeLocal, m_types.intType(), it.loc);
                advPos->value = makeAddInt(makeLocalRef(posLocal, m_types.intType(), it.loc), std::move(addSz), it.loc);
                blk->stmts.push_back(std::move(advPos));
            }
        }
        auto tailRef = makeLocalRef(arrLocal, arrTid, callLoc);
        blk->tailExpr = wrapUncheckedRefCastIfNeeded(std::move(tailRef), retType);
        return blk;
    }

    // 含未知长度的可迭代展开（如 Set / Range / 自定义 Iterator）：通过临时 ArrayList 收集再紧凑复制到 Array<T>
    TypeId arrListTid = instantiateGenericType("ArrayList", {elemType}, callLoc, m_currentFile);
    if (!m_types.isValid(arrListTid)) {
        diagError(m_currentFile, callLoc, "vararg iterable spread requires standard library 'ArrayList<T>'");
        return makeErr();
    }
    TypeId canonArrList = m_types.canonicalOf(arrListTid);
    auto sit = m_structs.find(canonArrList);
    if (sit == m_structs.end() || sit->second.primaryCtorFuncId == INVALID_LIR_ID) {
        return makeErr();
    }
    uint32_t addFuncId = INVALID_LIR_ID;
    if (auto addIt = sit->second.methodOverloads.find("add"); addIt != sit->second.methodOverloads.end()) {
        for (uint32_t mid : addIt->second) {
            if (m_funcSigs[mid].paramTypes.size() == 2u) {
                addFuncId = mid;
                break;
            }
        }
    }
    uint32_t getFuncId = INVALID_LIR_ID;
    if (auto getIt = sit->second.methodOverloads.find("get"); getIt != sit->second.methodOverloads.end()) {
        for (uint32_t mid : getIt->second) {
            if (m_funcSigs[mid].paramTypes.size() == 2u) {
                getFuncId = mid;
                break;
            }
        }
    }
    uint32_t sizeGetterId = INVALID_LIR_ID;
    if (auto spIt = sit->second.props.find("size"); spIt != sit->second.props.end()) {
        sizeGetterId = spIt->second.getterFuncId;
    }
    if (addFuncId == INVALID_LIR_ID || getFuncId == INVALID_LIR_ID || sizeGetterId == INVALID_LIR_ID) {
        return makeErr();
    }

    uint32_t listLocalId = allocLocalId();
    auto ctorCall = std::make_unique<HirExpr>();
    ctorCall->kind = HirExpr::Kind::Call;
    ctorCall->loc = callLoc;
    ctorCall->symbolId = sit->second.primaryCtorFuncId;
    ctorCall->type = arrListTid;
    const auto& ctorSig = m_funcSigs[sit->second.primaryCtorFuncId];
    ctorCall->callArgs = checkAndOrderCallArgs({}, ctorSig.paramTypes, ctorSig.paramNames, ctorSig.paramDefaults, 0, nullptr, &ctorSig);
    blk->stmts.push_back(makeVarDecl(listLocalId, "__vararg_tmp", arrListTid, true, std::move(ctorCall), callLoc));
    const TypeId addParamType = m_funcSigs[addFuncId].paramTypes[1];

    auto makeAddStmt = [&](std::unique_ptr<HirExpr> elemVal, const SourceLoc& loc) {
        auto addCall = std::make_unique<HirExpr>();
        addCall->kind = HirExpr::Kind::MethodCall;
        addCall->loc = loc;
        addCall->symbolId = addFuncId;
        addCall->type = m_funcSigs[addFuncId].returnType;
        addCall->object = makeLocalRef(listLocalId, arrListTid, loc);
        elemVal = coerceExprToType(std::move(elemVal), addParamType, loc, nullptr);
        elemVal = wrapUncheckedRefCastIfNeeded(std::move(elemVal), addParamType);
        addCall->callArgs.push_back(HirCallArgInit{1u, std::move(elemVal)});
        auto st = std::make_unique<HirStmt>();
        st->kind = HirStmt::Kind::Expr;
        st->loc = loc;
        st->expr = std::move(addCall);
        return st;
    };

    for (auto& it : items) {
        if (it.kind == PackedItem::Kind::Single) {
            blk->stmts.push_back(makeAddStmt(std::move(it.expr), it.loc));
        } else if (it.kind == PackedItem::Kind::IterSpread) {
            TypeId itType = it.iterOp.returnType;
            auto iterCall = std::make_unique<HirExpr>();
            iterCall->loc = it.loc;
            iterCall->type = itType;
            if (it.iterOp.isVirtual) {
                iterCall->kind = HirExpr::Kind::VirtualCall;
                iterCall->vcallIfaceHash = it.iterOp.ifaceHash;
                iterCall->vcallSlotIdx = it.iterOp.slotIdx;
                iterCall->object = std::move(it.expr);
            } else if (it.iterOp.isMemberExt) {
                iterCall->kind = HirExpr::Kind::Call;
                iterCall->symbolId = it.iterOp.funcId;
                iterCall->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[it.iterOp.dispatchThisIdx], it.loc)});
                iterCall->callArgs.push_back(HirCallArgInit{1u, std::move(it.expr)});
            } else {
                iterCall->kind = HirExpr::Kind::MethodCall;
                iterCall->symbolId = it.iterOp.funcId;
                iterCall->object = std::move(it.expr);
            }
            uint32_t itLocal = allocLocalId();
            blk->stmts.push_back(makeVarDecl(itLocal, "__spread_it", itType, !it.nextOp.isMutating, std::move(iterCall), it.loc));

            auto cond = std::make_unique<HirExpr>();
            cond->loc = it.loc;
            cond->type = m_types.booleanType();
            if (it.hasNextOp.isVirtual) {
                cond->kind = HirExpr::Kind::VirtualCall;
                cond->vcallIfaceHash = it.hasNextOp.ifaceHash;
                cond->vcallSlotIdx = it.hasNextOp.slotIdx;
                cond->object = makeLocalRef(itLocal, itType, it.loc);
            } else {
                cond->kind = HirExpr::Kind::MethodCall;
                cond->symbolId = it.hasNextOp.funcId;
                cond->object = makeLocalRef(itLocal, itType, it.loc);
            }

            auto nextCall = std::make_unique<HirExpr>();
            nextCall->loc = it.loc;
            nextCall->type = it.nextOp.returnType;
            if (it.nextOp.isVirtual) {
                nextCall->kind = HirExpr::Kind::VirtualCall;
                nextCall->vcallIfaceHash = it.nextOp.ifaceHash;
                nextCall->vcallSlotIdx = it.nextOp.slotIdx;
                nextCall->object = makeLocalRef(itLocal, itType, it.loc);
            } else {
                nextCall->kind = HirExpr::Kind::MethodCall;
                nextCall->symbolId = it.nextOp.funcId;
                nextCall->object = makeLocalRef(itLocal, itType, it.loc);
                if (it.nextOp.isMutating) {
                    nextCall->isMutatingCall = true;
                    nextCall->mutatingLValue.rootKind = HirLValue::RootKind::Local;
                    nextCall->mutatingLValue.rootId = itLocal;
                    nextCall->mutatingLValue.rootType = itType;
                }
            }

            auto loopBody = std::make_unique<HirExpr>();
            loopBody->kind = HirExpr::Kind::Block;
            loopBody->loc = it.loc;
            loopBody->type = m_types.unitType();
            loopBody->stmts.push_back(makeAddStmt(std::move(nextCall), it.loc));

            auto wh = std::make_unique<HirStmt>();
            wh->kind = HirStmt::Kind::While;
            wh->loc = it.loc;
            wh->loopId = nextLoopId();
            wh->cond = std::move(cond);
            wh->body = std::move(loopBody);
            blk->stmts.push_back(std::move(wh));
        } else {
            uint32_t spLocal = allocLocalId();
            blk->stmts.push_back(makeVarDecl(spLocal, "__sp_src", it.spType, true, std::move(it.expr), it.loc));
            uint32_t szLocal = allocLocalId();
            blk->stmts.push_back(makeVarDecl(szLocal, "__sp_sz", m_types.intType(), true, emitSizedSize(it, spLocal), it.loc));
            uint32_t idxLocal = allocLocalId();
            blk->stmts.push_back(makeVarDecl(idxLocal, "__sp_i", m_types.intType(), false, makeIntLit(0ULL, it.loc), it.loc));

            auto cond = std::make_unique<HirExpr>();
            cond->kind = HirExpr::Kind::Binary;
            cond->loc = it.loc;
            cond->binaryOp = HirBinaryOp::Lt;
            cond->type = m_types.booleanType();
            cond->lhs = makeLocalRef(idxLocal, m_types.intType(), it.loc);
            cond->rhs = makeLocalRef(szLocal, m_types.intType(), it.loc);

            auto loopBody = std::make_unique<HirExpr>();
            loopBody->kind = HirExpr::Kind::Block;
            loopBody->loc = it.loc;
            loopBody->type = m_types.unitType();
            loopBody->stmts.push_back(makeAddStmt(emitSizedGet(it, spLocal, idxLocal), it.loc));

            auto incSt = std::make_unique<HirStmt>();
            incSt->kind = HirStmt::Kind::Assign;
            incSt->loc = it.loc;
            incSt->assignOp = AssignOp::Assign;
            incSt->lvalue.rootKind = HirLValue::RootKind::Local;
            incSt->lvalue.rootId = idxLocal;
            incSt->lvalue.rootType = m_types.intType();
            incSt->value = makeAddInt(makeLocalRef(idxLocal, m_types.intType(), it.loc), makeIntLit(1ULL, it.loc), it.loc);
            loopBody->stmts.push_back(std::move(incSt));

            auto wh = std::make_unique<HirStmt>();
            wh->kind = HirStmt::Kind::While;
            wh->loc = it.loc;
            wh->loopId = nextLoopId();
            wh->cond = std::move(cond);
            wh->body = std::move(loopBody);
            blk->stmts.push_back(std::move(wh));
        }
    }

    auto sizeCall = std::make_unique<HirExpr>();
    sizeCall->kind = HirExpr::Kind::PropGetCall;
    sizeCall->loc = callLoc;
    sizeCall->symbolId = sizeGetterId;
    sizeCall->type = m_types.intType();
    sizeCall->object = makeLocalRef(listLocalId, arrListTid, callLoc);
    uint32_t finalLenLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(finalLenLocal, "__va_len", m_types.intType(), true, std::move(sizeCall), callLoc));

    uint32_t outArrLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(outArrLocal, "__vararg_arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(finalLenLocal, m_types.intType(), callLoc), callLoc), callLoc));

    uint32_t cIdxLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(cIdxLocal, "__va_ci", m_types.intType(), false, makeIntLit(0ULL, callLoc), callLoc));

    auto cCond = std::make_unique<HirExpr>();
    cCond->kind = HirExpr::Kind::Binary;
    cCond->loc = callLoc;
    cCond->binaryOp = HirBinaryOp::Lt;
    cCond->type = m_types.booleanType();
    cCond->lhs = makeLocalRef(cIdxLocal, m_types.intType(), callLoc);
    cCond->rhs = makeLocalRef(finalLenLocal, m_types.intType(), callLoc);

    auto copyBody = std::make_unique<HirExpr>();
    copyBody->kind = HirExpr::Kind::Block;
    copyBody->loc = callLoc;
    copyBody->type = m_types.unitType();

    auto listGet = std::make_unique<HirExpr>();
    listGet->kind = HirExpr::Kind::MethodCall;
    listGet->loc = callLoc;
    listGet->symbolId = getFuncId;
    listGet->type = m_funcSigs[getFuncId].returnType;
    listGet->object = makeLocalRef(listLocalId, arrListTid, callLoc);
    listGet->callArgs.push_back(HirCallArgInit{1u, makeLocalRef(cIdxLocal, m_types.intType(), callLoc)});
    auto castedGet = wrapUncheckedRefCastIfNeeded(std::move(listGet), elemType);
    copyBody->stmts.push_back(makeArrayStoreStmt(outArrLocal, makeLocalRef(cIdxLocal, m_types.intType(), callLoc), std::move(castedGet), callLoc));

    auto incC = std::make_unique<HirStmt>();
    incC->kind = HirStmt::Kind::Assign;
    incC->loc = callLoc;
    incC->assignOp = AssignOp::Assign;
    incC->lvalue.rootKind = HirLValue::RootKind::Local;
    incC->lvalue.rootId = cIdxLocal;
    incC->lvalue.rootType = m_types.intType();
    incC->value = makeAddInt(makeLocalRef(cIdxLocal, m_types.intType(), callLoc), makeIntLit(1ULL, callLoc), callLoc);
    copyBody->stmts.push_back(std::move(incC));

    auto copyWhile = std::make_unique<HirStmt>();
    copyWhile->kind = HirStmt::Kind::While;
    copyWhile->loc = callLoc;
    copyWhile->loopId = nextLoopId();
    copyWhile->cond = std::move(cCond);
    copyWhile->body = std::move(copyBody);
    blk->stmts.push_back(std::move(copyWhile));

    auto tailRef = makeLocalRef(outArrLocal, arrTid, callLoc);
    blk->tailExpr = wrapUncheckedRefCastIfNeeded(std::move(tailRef), retType);
    return blk;
}

std::unique_ptr<HirExpr> TypeChecker::buildVarargListExpr(TypeId elemType, const std::vector<AstCallArgView>& varargViews, const SourceLoc& callLoc) {
    return buildCompactArrayFromElems(elemType, varargViews, false, callLoc);
}

namespace {

bool splitTopLevelLogicalArgs(std::string_view inner, std::vector<std::string>& out, bool allowTrailingEmpty) {
    out.clear();
    if (inner.empty()) {
        return true;
    }
    int angleDepth = 0;
    int parenDepth = 0;
    size_t start = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (c == '<') {
            ++angleDepth;
        } else if (c == '>') {
            if (i > 0 && inner[i - 1] == '-') {
                continue;
            }
            --angleDepth;
            if (angleDepth < 0) {
                return false;
            }
        } else if (c == '(') {
            ++parenDepth;
        } else if (c == ')') {
            --parenDepth;
            if (parenDepth < 0) {
                return false;
            }
        } else if (c == ',' && angleDepth == 0 && parenDepth == 0) {
            out.emplace_back(inner.substr(start, i - start));
            start = i + 1;
        }
    }
    if (angleDepth != 0 || parenDepth != 0) {
        return false;
    }
    if (start < inner.size()) {
        out.emplace_back(inner.substr(start));
    } else if (!allowTrailingEmpty) {
        return false;
    }
    return true;
}

} // namespace

TypeId TypeChecker::resolveLogicalTypeSignature(const std::string& sig, const std::string& preferFile) {
    if (sig.empty() || sig == "<invalid>" || sig.starts_with("local:") || sig.starts_with("#")) {
        return INVALID_TYPE_ID;
    }
    auto verifyRoundTrip = [&](TypeId tid) -> TypeId {
        if (!m_types.isValid(tid)) {
            return INVALID_TYPE_ID;
        }
        return (logicalSignature(tid) == sig) ? tid : INVALID_TYPE_ID;
    };

    if (sig.back() == '?') {
        TypeId base = resolveLogicalTypeSignature(sig.substr(0, sig.size() - 1), preferFile);
        if (!m_types.isValid(base)) {
            return INVALID_TYPE_ID;
        }
        TypeId res = (base == m_types.nothingType()) ? m_types.nullableNothingType() : m_types.internNullable(base);
        return verifyRoundTrip(res);
    }

    if (sig.starts_with("(") || sig.starts_with("receiver(")) {
        bool isRecv = sig.starts_with("receiver(");
        size_t openPos = isRecv ? 8u : 0u;
        int parenDepth = 0;
        int angleDepth = 0;
        size_t closePos = std::string::npos;
        for (size_t i = openPos; i < sig.size(); ++i) {
            char c = sig[i];
            if (c == '(') {
                ++parenDepth;
            } else if (c == ')') {
                --parenDepth;
                if (parenDepth == 0 && angleDepth == 0) {
                    closePos = i;
                    break;
                }
            } else if (c == '<') {
                ++angleDepth;
            } else if (c == '>' && !(i > 0 && sig[i - 1] == '-')) {
                --angleDepth;
            }
        }
        if (closePos == std::string::npos || closePos + 3u > sig.size() || sig.compare(closePos + 1u, 2u, "->") != 0) {
            return INVALID_TYPE_ID;
        }
        std::vector<std::string> paramStrs;
        std::string_view paramsView(sig.data() + openPos + 1u, closePos - openPos - 1u);
        if (!paramsView.empty() && !splitTopLevelLogicalArgs(paramsView, paramStrs, false)) {
            return INVALID_TYPE_ID;
        }
        std::vector<TypeId> paramTids;
        paramTids.reserve(paramStrs.size());
        for (const auto& ps : paramStrs) {
            TypeId pt = resolveLogicalTypeSignature(ps, preferFile);
            if (!m_types.isValid(pt)) {
                return INVALID_TYPE_ID;
            }
            paramTids.push_back(pt);
        }
        TypeId retTid = resolveLogicalTypeSignature(sig.substr(closePos + 3u), preferFile);
        if (!m_types.isValid(retTid)) {
            return INVALID_TYPE_ID;
        }
        return verifyRoundTrip(m_types.internFunction(paramTids, retTid, isRecv));
    }

    if (sig.starts_with("InlineArray<") && sig.back() == '>') {
        std::vector<std::string> parts;
        if (!splitTopLevelLogicalArgs(std::string_view(sig.data() + 12u, sig.size() - 13u), parts, false) || parts.size() != 2u) {
            return INVALID_TYPE_ID;
        }
        TypeId elemTid = resolveLogicalTypeSignature(parts[0], preferFile);
        if (!m_types.isValid(elemTid)) {
            return INVALID_TYPE_ID;
        }
        uint32_t arrLen = 0;
        try {
            unsigned long parsed = std::stoul(parts[1]);
            arrLen = static_cast<uint32_t>(parsed);
        } catch (...) {
            return INVALID_TYPE_ID;
        }
        return verifyRoundTrip(m_types.internArray(elemTid, arrLen));
    }
    if (sig.starts_with("Range<") && sig.back() == '>') {
        TypeId elemTid = resolveLogicalTypeSignature(sig.substr(6u, sig.size() - 7u), preferFile);
        return m_types.isValid(elemTid) ? verifyRoundTrip(m_types.internRange(elemTid)) : INVALID_TYPE_ID;
    }
    if (sig.starts_with("RawArray<") && sig.back() == '>') {
        TypeId elemTid = resolveLogicalTypeSignature(sig.substr(9u, sig.size() - 10u), preferFile);
        return m_types.isValid(elemTid) ? verifyRoundTrip(m_types.internRawArray(elemTid)) : INVALID_TYPE_ID;
    }
    if (sig.starts_with("Array<") && sig.back() == '>') {
        std::vector<std::string> parts;
        if (!splitTopLevelLogicalArgs(std::string_view(sig.data() + 6u, sig.size() - 7u), parts, true) || parts.size() != 1u) {
            return INVALID_TYPE_ID;
        }
        TypeId elemTid = resolveLogicalTypeSignature(parts[0], preferFile);
        if (!m_types.isValid(elemTid)) {
            return INVALID_TYPE_ID;
        }
        auto arrIt = m_genericTypes.find("Array");
        if (arrIt != m_genericTypes.end()) {
            for (const auto& gt : arrIt->second) {
                if (gt.ownerModule == "std" && gt.astDecl != nullptr) {
                    return verifyRoundTrip(instantiateGenericType(gt.name, {elemTid}, gt.astDecl->loc, gt.sourceFile));
                }
            }
        }
        return INVALID_TYPE_ID;
    }

    size_t firstAngle = sig.find('<');
    size_t dcolon = sig.find("::");
    if (dcolon != std::string::npos && (firstAngle == std::string::npos || dcolon < firstAngle)) {
        std::string modName = sig.substr(0, dcolon);
        std::string rest = sig.substr(dcolon + 2u);
        size_t lt = rest.find('<');
        if (lt != std::string::npos) {
            if (rest.back() != '>') {
                return INVALID_TYPE_ID;
            }
            std::string nsAndPath = rest.substr(0, lt);
            std::vector<std::string> argStrs;
            if (!splitTopLevelLogicalArgs(std::string_view(rest.data() + lt + 1u, rest.size() - lt - 2u), argStrs, true) || argStrs.empty()) {
                return INVALID_TYPE_ID;
            }
            std::vector<TypeId> argTids;
            argTids.reserve(argStrs.size());
            for (const auto& as : argStrs) {
                TypeId at = resolveLogicalTypeSignature(as, preferFile);
                if (!m_types.isValid(at)) {
                    return INVALID_TYPE_ID;
                }
                argTids.push_back(at);
            }
            const GenericTypeTemplate* matchedGt = nullptr;
            const GenericTypeTemplate* preferredGt = nullptr;
            size_t matchCount = 0;
            size_t preferredCount = 0;
            for (const auto& [gname, glist] : m_genericTypes) {
                (void)gname;
                for (const auto& gt : glist) {
                    if (gt.ownerModule != modName || gt.astDecl == nullptr) {
                        continue;
                    }
                    std::string effNs = gt.ownerNamespace.empty() ? gt.ownerModule : gt.ownerNamespace;
                    if (effNs + "." + gt.name == nsAndPath) {
                        matchedGt = &gt;
                        ++matchCount;
                        if (!preferFile.empty() && gt.sourceFile == preferFile) {
                            preferredGt = &gt;
                            ++preferredCount;
                        }
                    }
                }
            }
            if (matchCount > 1) {
                if (preferredCount == 1) {
                    matchedGt = preferredGt;
                } else {
                    return INVALID_TYPE_ID;
                }
            }
            if (matchedGt == nullptr || matchedGt->astDecl->typeParams.size() != argTids.size()) {
                return INVALID_TYPE_ID;
            }
            TypeId tid = instantiateGenericType(matchedGt->name, argTids, matchedGt->astDecl->loc, matchedGt->sourceFile);
            return verifyRoundTrip(tid);
        }

        TypeId matchedTid = INVALID_TYPE_ID;
        TypeId preferredTid = INVALID_TYPE_ID;
        size_t matchCount = 0;
        size_t preferredCount = 0;
        auto tryMatchNominal = [&](TypeId tid, const std::string& ownerMod, const std::string& srcFile) {
            TypeId canon = m_types.canonicalOf(tid);
            const TypeInfo& ti = m_types.get(canon);
            if (!ti.genericBaseName.empty() || ti.isLocal || ti.isAnonymous || ownerMod != modName) {
                return;
            }
            std::string stripped = ti.mangleName.substr(0, ti.mangleName.find("$f"));
            if (stripped == rest) {
                if (!m_types.isValid(matchedTid) || matchedTid != canon) {
                    matchedTid = canon;
                    ++matchCount;
                }
                if (!preferFile.empty() && srcFile == preferFile && (!m_types.isValid(preferredTid) || preferredTid != canon)) {
                    preferredTid = canon;
                    ++preferredCount;
                }
            }
        };
        for (const auto& [tid, sm] : m_structs) {
            tryMatchNominal(tid, sm.ownerModule, sm.sourceFile);
        }
        for (const auto& [tid, im] : m_interfaces) {
            tryMatchNominal(tid, im.ownerModule, im.sourceFile);
        }
        if (matchCount > 1) {
            if (preferredCount == 1) {
                matchedTid = preferredTid;
            } else {
                return INVALID_TYPE_ID;
            }
        }
        return verifyRoundTrip(matchedTid);
    }

    if (auto annIt = m_typeByName.find(sig); annIt != m_typeByName.end() && m_annotationClasses.contains(annIt->second)) {
        return verifyRoundTrip(annIt->second);
    }

    TypeId builtin = m_types.lookupBuiltin(sig);
    if (!m_types.isValid(builtin)) {
        if (sig == "AnyRef") {
            builtin = m_types.anyRefType();
        } else if (sig == "NativeHandle") {
            builtin = m_types.nativeHandleType();
        } else if (sig == "Nothing") {
            builtin = m_types.nothingType();
        } else if (sig == "Unit") {
            builtin = m_types.unitType();
        } else if (sig == "TypeWitness") {
            builtin = m_types.typeWitnessType();
        }
    }
    return verifyRoundTrip(builtin);
}

void TypeChecker::runSharedGenericVerifyProbes(HirModule& mod) {
    std::unordered_set<std::string> probedModules;
    for (const auto& p : m_sharedVerifyProbes) {
        probedModules.insert(p.moduleName);
    }

    // 预先物化被探测依赖模块的可共享泛型宿主类型，确保其上的泛型成员方法模板已登记到 m_structs
    std::vector<std::pair<std::string, std::string>> depSharedOwners;
    for (const auto& [gname, glist] : m_genericTypes) {
        (void)gname;
        for (const auto& gt : glist) {
            if (gt.isDep && probedModules.contains(gt.ownerModule) && canPreMaterializeSharedGeneric(gt)) {
                depSharedOwners.emplace_back(gt.name, gt.sourceFile);
            }
        }
    }
    for (const auto& [bn, srcFile] : depSharedOwners) {
        const auto* gt = lookupGenericTypeTemplate(bn, srcFile);
        if (gt == nullptr || gt->astDecl == nullptr) {
            continue;
        }
        std::vector<TypeId> sharedArgs;
        sharedArgs.reserve(gt->astDecl->typeParams.size());
        for (const auto& tp : gt->astDecl->typeParams) {
            sharedArgs.push_back(resolveSharedRefTypeParamBinding(tp.name, gt->astDecl->typeParams, gt->astDecl->whereConstraints, gt->sourceFile));
        }
        m_preMaterializingSharedType = true;
        (void)instantiateGenericType(bn, sharedArgs, gt->astDecl->loc, gt->sourceFile);
        m_preMaterializingSharedType = false;
    }
    drainPendingGenericInstantiations(mod);

    auto makePanicPlaceholder = [&](const SourceLoc& loc) {
        auto msg = std::make_unique<HirExpr>();
        msg->kind = HirExpr::Kind::StringLit;
        msg->loc = loc;
        msg->type = m_types.stringType();
        msg->stringValue = "probe";

        auto p = std::make_unique<HirExpr>();
        p->kind = HirExpr::Kind::Panic;
        p->loc = loc;
        p->type = m_types.nothingType();
        p->operand = std::move(msg);
        return p;
    };

    for (size_t pi = 0; pi < m_sharedVerifyProbes.size(); ++pi) {
        const auto& probe = m_sharedVerifyProbes[pi];
        SourceLoc probeLoc{1, 1, 0, 0};

        std::vector<TypeId> rawArgs;
        rawArgs.reserve(probe.logicalTypeArgs.size());
        bool argsOk = true;
        for (const auto& argSig : probe.logicalTypeArgs) {
            TypeId tid = resolveLogicalTypeSignature(argSig);
            if (!m_types.isValid(tid)) {
                diagError(m_sourceFile, probeLoc, "cannot resolve logical type argument '" + argSig + "' for shared generic '" + probe.templateKey + "'");
                argsOk = false;
                break;
            }
            rawArgs.push_back(tid);
        }
        drainPendingGenericInstantiations(mod);
        if (!argsOk) {
            continue;
        }

        if (probe.isTypeTemplate) {
            const GenericTypeTemplate* matchedGt = nullptr;
            for (const auto& [gname, glist] : m_genericTypes) {
                (void)gname;
                for (const auto& gt : glist) {
                    if (gt.ownerModule == probe.moduleName && gt.sourceFile == probe.targetFile && gt.astDecl != nullptr && gt.astDecl->loc.offset == probe.targetOffset && gt.name == probe.targetName) {
                        matchedGt = &gt;
                        break;
                    }
                }
                if (matchedGt != nullptr) {
                    break;
                }
            }
            if (matchedGt == nullptr || matchedGt->astDecl->typeParams.size() != rawArgs.size()) {
                diagError(m_sourceFile, probeLoc, "missing or arity-changed generic type template '" + probe.templateKey + "'");
                continue;
            }
            std::string savedFile = m_currentFile;
            m_currentFile = m_sourceFile;
            TypeId instTid = instantiateGenericType(matchedGt->name, rawArgs, matchedGt->astDecl->loc, matchedGt->sourceFile);
            drainPendingGenericInstantiations(mod);
            m_currentFile = savedFile;
            if (!m_types.isValid(instTid)) {
                diagError(m_sourceFile, probeLoc, "failed to instantiate generic type template '" + probe.templateKey + "'");
                continue;
            }

            uint32_t fnId = static_cast<uint32_t>(m_funcSigs.size());
            FuncSig sig;
            sig.id = fnId;
            sig.name = "__ykdev_probe_type_" + std::to_string(pi);
            sig.sourceFile = m_sourceFile;
            sig.visibility = AstVisibility::Private;
            sig.paramNames = {"p"};
            sig.paramTypes = {instTid};
            sig.paramDefaults = {nullptr};
            sig.returnType = m_types.unitType();
            sig.returnTypeKnown = true;
            sig.ownerModule = m_moduleName;
            sig.ownerNamespace = m_moduleName;
            m_funcSigs.push_back(std::move(sig));
            m_funcChecked.push_back(true);

            HirFunction hf;
            hf.id = fnId;
            hf.loc = probeLoc;
            hf.sourceFile = m_sourceFile;
            hf.ownerNamespace = m_moduleName;
            hf.name = "__ykdev_probe_type_" + std::to_string(pi);
            hf.params.push_back(HirParam{0u, probeLoc, "p", instTid});
            hf.returnType = m_types.unitType();
            hf.localCount = 1u;
            hf.isExprBody = true;
            auto unitExpr = std::make_unique<HirExpr>();
            unitExpr->kind = HirExpr::Kind::UnitLit;
            unitExpr->loc = probeLoc;
            unitExpr->type = m_types.unitType();
            hf.body = std::move(unitExpr);
            mod.functions.push_back(std::move(hf));
            continue;
        }

        size_t hashPos = probe.templateKey.rfind('#');
        std::string expectedKeyPrefix = (hashPos == std::string::npos) ? probe.templateKey : probe.templateKey.substr(0, hashPos);
        const GenericFuncTemplate* matchedGf = nullptr;
        auto tryMatchGroup = [&](const std::unordered_map<std::string, std::vector<GenericFuncTemplate>>& groups, TypeId ownerTid) {
            for (const auto& [fname, flist] : groups) {
                (void)fname;
                for (const auto& gf : flist) {
                    if (gf.ownerModule != probe.moduleName || gf.sourceFile != probe.targetFile || gf.astDecl == nullptr || gf.astDecl->loc.offset != probe.targetOffset) {
                        continue;
                    }
                    std::string ns = gf.ownerNamespace.empty() ? gf.ownerModule : gf.ownerNamespace;
                    std::string ownerPrefix;
                    if (m_types.isValid(ownerTid)) {
                        ownerPrefix = m_types.get(m_types.canonicalOf(ownerTid)).mangleName + ".";
                    }
                    if ("gfunc:" + ns + "::" + ownerPrefix + gf.astDecl->name == expectedKeyPrefix) {
                        matchedGf = &gf;
                        return;
                    }
                }
            }
        };
        tryMatchGroup(m_genericFuncs, INVALID_TYPE_ID);
        if (matchedGf == nullptr) {
            tryMatchGroup(m_genericExtFuncs, INVALID_TYPE_ID);
        }
        if (matchedGf == nullptr) {
            for (const auto& [tid, sm] : m_structs) {
                if (sm.ownerModule == probe.moduleName) {
                    tryMatchGroup(sm.genericMethods, tid);
                    if (matchedGf != nullptr) {
                        break;
                    }
                }
            }
        }
        if (matchedGf == nullptr || matchedGf->astDecl->typeParams.size() != rawArgs.size()) {
            diagError(m_sourceFile, probeLoc, "missing or arity-changed generic function template '" + probe.templateKey + "'");
            continue;
        }

        std::string savedFile = m_currentFile;
        m_currentFile = m_sourceFile;
        bool usedSharing = false;
        TypeId logicalRet = INVALID_TYPE_ID;
        std::vector<TypeId> logicalParams;
        uint32_t calleeFid = instantiateGenericFunc(*matchedGf, 0u, rawArgs, matchedGf->astDecl->loc, usedSharing, logicalRet, logicalParams);
        drainPendingGenericInstantiations(mod);
        m_currentFile = savedFile;
        if (calleeFid == INVALID_LIR_ID || calleeFid >= mod.functions.size()) {
            diagError(m_sourceFile, probeLoc, "failed to instantiate generic function template '" + probe.templateKey + "'");
            continue;
        }

        const auto& calleeFn = mod.functions[calleeFid];
        auto callExpr = std::make_unique<HirExpr>();
        callExpr->kind = HirExpr::Kind::Call;
        callExpr->loc = probeLoc;
        callExpr->symbolId = calleeFid;
        callExpr->type = calleeFn.returnType;
        for (size_t ai = 0; ai < calleeFn.params.size(); ++ai) {
            callExpr->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(ai), makePanicPlaceholder(probeLoc)});
        }
        auto gc = std::make_shared<HirGenericCall>();
        gc->arguments = rawArgs;
        gc->parameters = (logicalParams.size() == calleeFn.params.size()) ? logicalParams : std::vector<TypeId>{};
        if (gc->parameters.empty()) {
            for (const auto& cp : calleeFn.params) {
                gc->parameters.push_back(cp.type);
            }
        }
        gc->argBindings.resize(rawArgs.size());
        callExpr->genericCall = std::move(gc);

        auto stmt = std::make_unique<HirStmt>();
        stmt->kind = HirStmt::Kind::Expr;
        stmt->loc = probeLoc;
        stmt->expr = std::move(callExpr);

        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = probeLoc;
        blk->type = m_types.unitType();
        blk->stmts.push_back(std::move(stmt));

        uint32_t fnId = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = fnId;
        sig.name = "__ykdev_probe_fn_" + std::to_string(pi);
        sig.sourceFile = m_sourceFile;
        sig.visibility = AstVisibility::Private;
        sig.returnType = m_types.unitType();
        sig.returnTypeKnown = true;
        sig.ownerModule = m_moduleName;
        sig.ownerNamespace = m_moduleName;
        m_funcSigs.push_back(std::move(sig));
        m_funcChecked.push_back(true);

        HirFunction hf;
        hf.id = fnId;
        hf.loc = probeLoc;
        hf.sourceFile = m_sourceFile;
        hf.ownerNamespace = m_moduleName;
        hf.name = "__ykdev_probe_fn_" + std::to_string(pi);
        hf.returnType = m_types.unitType();
        hf.localCount = 0u;
        hf.body = std::move(blk);
        mod.functions.push_back(std::move(hf));
    }
}

} // namespace yk
