#include "frontend/hir_slots.hpp"
#include "frontend/typechecker.hpp"
#include <chrono>

#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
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

int TypeChecker::matchSymbolInFileScope(const FileScope* cur, const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, const std::string& queryName) const {
    std::string effectiveOwnerMod = ownerModule.empty() ? m_moduleName : ownerModule;
    std::string effectiveOwnerNs = ownerNs.empty() ? effectiveOwnerMod : ownerNs;

    // @PublishedApi 仅允许声明模块在公开展开体中使用 internal，不改变调用方的名称查找范围
    if (cur != nullptr) {
        if (effectiveOwnerMod == cur->moduleName) {
            if (vis == AstVisibility::Private && ownerFileId != cur->fileId) {
                return 0;
            }
        } else if (vis != AstVisibility::Public) {
            return 0;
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

int TypeChecker::matchSymbolInCurrentFile(const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, const std::string& queryName) const {
    return matchSymbolInFileScope(currentFileScope(), symName, ownerModule, ownerNs, ownerFileId, vis, queryName);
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
            int prio = matchSymbolInFileScope(fs, info.decl->name, info.ownerModule, info.ownerNamespace, info.ownerFileId, info.decl->visibility, queryName);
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
        int rank = matchSymbolInFileScope(fs, root, source->moduleName, source->namespaceName, source->fileId, d.visibility, requested);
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
            int prio =
                gt.name.find('.') != std::string::npos ? matchTypePath(fs, gt.name, gt.sourceFile, queryName) : matchSymbolInFileScope(fs, gt.name, gt.ownerModule, gt.ownerNamespace, gt.ownerFileId, gt.astDecl->visibility, queryName);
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

// 编译时检查声明可见性和嵌套深度，宿主绑定时再按字段及回调流向检查实际契约
void TypeChecker::checkNativeSignature(TypeId tid, const SourceLoc& loc, const std::string& file, int depth) {
    if (!m_types.isValid(tid))
        return;
    if (depth > 32) {
        diagError(file, loc, "@Native declaration: type signature is nested too deeply");
        return;
    }
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
        checkNativeSignature(ti.elemType, loc, file, depth + 1);
        return;
    }
    if (ti.kind == TypeKind::Function) {
        for (TypeId pt : ti.funcParamTypes) {
            checkNativeSignature(pt, loc, file, depth + 1);
        }
        checkNativeSignature(ti.funcReturnType, loc, file, depth + 1);
        return;
    }
    if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        checkNativeSignature(m_types.builtinArrayElemType(tid), loc, file, depth + 1);
        return;
    }
    for (TypeId ga : ti.genericDisplayArgs) {
        checkNativeSignature(ga, loc, file, depth + 1);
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
                    if (matchSymbolInCurrentFile(fs.name, fs.ownerModule, fs.ownerNamespace, fs.ownerFileId, fs.visibility, name) > 0) {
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
                    if (matchSymbolInCurrentFile(gf.name, gf.ownerModule, gf.ownerNamespace, gf.ownerFileId, gf.astDecl->visibility, name) > 0) {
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
    // 泛型所有者的方法随下方类型声明检查。消费方物化的本地实例不属于消费方的公开声明
    for (const auto& [tid, smeta] : m_structs) {
        if (smeta.isDep || !m_types.get(tid).genericBaseName.empty() || (smeta.visibility != AstVisibility::Public && !smeta.isPublishedApi)) {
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

// 普通函数和挂起函数都用完整逻辑类型，物理参数与布局另行核验
std::string TypeChecker::canonicalTypeSigString(TypeId tid) const {
    return m_types.contextSigOf(tid);
}

// 声明与归档需保留开放参数的来源，闭合子树沿用运行期类型编码
std::string TypeChecker::logicalSignature(TypeId tid) const {
    if (!m_types.isValid(tid))
        return "<invalid>";
    if (auto p = m_parameterKeys.find(tid); p != m_parameterKeys.end())
        return p->second;
    const auto& ti = m_types.get(tid);
    if (ti.isLocal || ti.isAnonymous)
        return "local:" + ti.name;
    return m_types.contextSigOf(tid, [&](TypeId t) { return logicalSignature(t); });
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
    if (sig.isSuspend) {
        key += " suspend";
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
    if (sig.isSuspend)
        desc += "|susp=1";
    if (sig.varargParamIndex >= 0)
        desc += "|vararg=" + std::to_string(sig.varargParamIndex);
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

TypeChecker::TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag) : m_moduleName(std::move(moduleName)), m_sourceFile(std::move(sourceFile)), m_currentFile(m_sourceFile), m_diag(diag) {
    m_symTypes.setNullCheckRule([this](const SymTypeNode& node) { return isNullCheckOpaque(node.kind == SymTypeKind::Generic ? findCanonBySymDecl(node.declMangle) : node.concreteType); });
}

TypeChecker::~TypeChecker() = default;

SymTypeId TypeChecker::concreteSym(TypeId tid) {
    if (!m_types.isValid(tid)) {
        return INVALID_SYM_TYPE_ID;
    }
    std::unordered_map<TypeId, TypeId> varBoxToVal;
    for (const auto& [vt, bt] : m_varBoxClasses) {
        varBoxToVal.emplace(bt, vt);
    }
    std::unordered_map<TypeId, TypeId> samToIface;
    for (const auto& [it, sw] : m_samWrappers) {
        samToIface.emplace(sw.classType, it);
    }
    return m_symTypes.fromTypeId(m_types, tid, varBoxToVal.empty() ? nullptr : &varBoxToVal, samToIface.empty() ? nullptr : &samToIface);
}

TypeId TypeChecker::lookupTypeParamBinding(const std::string& name) const {
    for (size_t si = m_typeParamStack.size(); si > 0u; --si) {
        const auto& bindings = m_typeParamStack[si - 1u].bindings;
        if (auto it = bindings.find(name); it != bindings.end()) {
            return it->second;
        }
    }
    return INVALID_TYPE_ID;
}

SymTypeId TypeChecker::expectedSymOf(TypeId expectedType) {
    if (!m_symTypeActive || !m_types.isValid(expectedType)) {
        return INVALID_SYM_TYPE_ID;
    }
    return m_symTypes.isValid(m_state.expectedSym) ? m_state.expectedSym : independentConcreteSym(expectedType);
}

SymTypeId TypeChecker::declaredElemSymType(const AstExpr& expr, TypeId expectedType) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    if (!expr.callTypeArgs.empty()) {
        const SymTypeId sym = resolveSymTypeName(expr.callTypeArgs[0], m_currentFile);
        return m_symTypes.isValid(sym) ? sym : m_symTypes.unknown();
    }
    if (!m_types.isValid(expectedType)) {
        return INVALID_SYM_TYPE_ID;
    }
    const TypeInfo& ti = m_types.get(m_types.unwrapNullable(expectedType));
    if (ti.kind != TypeKind::InlineArray && !(ti.kind == TypeKind::Class && ti.isBuiltinArray)) {
        return INVALID_SYM_TYPE_ID;
    }
    const SymTypeNode& node = m_symTypes.get(m_symTypes.unwrapNullable(expectedSymOf(expectedType)));
    return node.kind == SymTypeKind::BuiltinArray || node.kind == SymTypeKind::InlineArray ? node.elem : m_symTypes.unknown();
}

bool TypeChecker::isExactValueType(TypeId type) const {
    const TypeId core = m_types.unwrapNullable(type);
    const TypeInfo& ti = m_types.get(core);
    if (m_types.isReference(core) || m_types.canonicalOf(core) != core) {
        return false;
    }
    if (ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range) {
        return isExactValueType(ti.elemType);
    }
    return std::ranges::all_of(ti.genericDisplayArgs, [&](TypeId arg) { return isExactValueType(arg); });
}

SymTypeId TypeChecker::independentConcreteSym(TypeId tid) {
    const SymTypeId sym = concreteSym(tid);
    if (!m_symTypeActive) {
        return sym;
    }
    if (!m_symTypes.isValid(sym) || (m_state.hasInstanceNarrowing && !isExactValueType(tid))) {
        return m_symTypes.unknown();
    }
    // 共享实例把形参绑定为 AnyRef 或其上界，具体类型相等不能说明来源，凡是出现形参绑定的类型都视为未证
    // 其余引用类绑定（可空引用、含擦除实参的结构体、按实例特化的类）还能派生出成员与分量类型，同样取决于实参，无法逐一排除；完全特化的值类型则没有被擦除的部分
    auto isOpaqueBinding = [&](const SymTypeParamScope& sc, const std::string& name, TypeId bound) {
        if (bound == m_types.anyRefType() || isExactValueType(bound)) {
            return true;
        }
        const auto ait = sc.declBoundAsts.find(name);
        return m_types.get(bound).kind == TypeKind::Interface && ait != sc.declBoundAsts.end() && std::ranges::any_of(ait->second, [&](const AstTypeName* b) { return resolveSymTypeName(*b, sc.declFiles.at(name)) == concreteSym(bound); });
    };
    std::unordered_set<std::string> names;
    for (const auto& sc : m_symTypeParamStack) {
        if (sc.hidesOuterParams) {
            return m_symTypes.unknown();
        }
        for (const auto& [name, paramSym] : sc.bindings) {
            const TypeId boundType = names.insert(name).second ? lookupTypeParamBinding(name) : INVALID_TYPE_ID;
            const SymTypeId bound = concreteSym(boundType);
            if (m_symTypes.isValid(bound) && bound == paramSym) {
                continue;
            }
            if (!m_symTypes.isValid(bound) || m_symTypes.mentions(sym, bound) || !isOpaqueBinding(sc, name, boundType)) {
                return m_symTypes.unknown();
            }
        }
    }
    return sym;
}

SymTypeId TypeChecker::symTypeWithVarBoxOrSam(TypeId tid, SymTypeId valOrIfaceSym) {
    if (!m_symTypes.isValid(valOrIfaceSym)) {
        return concreteSym(tid);
    }
    for (const auto& [vt, bt] : m_varBoxClasses) {
        if (bt == tid) {
            return m_symTypes.internVarBox(valOrIfaceSym);
        }
    }
    for (const auto& [it, sw] : m_samWrappers) {
        if (sw.classType == tid) {
            return m_symTypes.internSam(valOrIfaceSym);
        }
    }
    return valOrIfaceSym;
}

SymTypeId TypeChecker::lookupSymTypeParam(const std::string& name, TypeId* outBound, std::string* outFile, const std::vector<const AstTypeName*>** outBoundAsts) const {
    for (size_t si = m_symTypeParamStack.size(); si > 0u; --si) {
        const auto& sc = m_symTypeParamStack[si - 1u];
        auto it = sc.bindings.find(name);
        if (it != sc.bindings.end()) {
            if (outBound != nullptr) {
                auto bit = sc.declBounds.find(name);
                *outBound = (bit != sc.declBounds.end()) ? bit->second : INVALID_TYPE_ID;
            }
            if (outFile != nullptr) {
                auto fit = sc.declFiles.find(name);
                *outFile = (fit != sc.declFiles.end()) ? fit->second : std::string{};
            }
            if (outBoundAsts != nullptr) {
                auto ait = sc.declBoundAsts.find(name);
                *outBoundAsts = (ait != sc.declBoundAsts.end()) ? &ait->second : nullptr;
            }
            return it->second;
        }
    }
    return INVALID_SYM_TYPE_ID;
}

std::string TypeChecker::formatSymType(SymTypeId id, bool forFuncSig) const {
    return m_symTypes.format(id, forFuncSig, m_types, currentSymDeclScope());
}

SymDeclId TypeChecker::symDeclOf(const void* decl) const {
    if (decl == nullptr) {
        return INVALID_SYM_DECL_ID;
    }
    return m_symDeclIds.try_emplace(decl, static_cast<SymDeclId>(m_symDeclIds.size() + 1u)).first->second;
}

SymDeclId TypeChecker::symDeclOfType(TypeId tid) const {
    if (!m_types.isValid(tid)) {
        return INVALID_SYM_DECL_ID;
    }
    const TypeId canon = m_types.canonicalOf(tid);
    if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
        if (sit->second.astDecl == nullptr) {
            // 按需合成的 Boxed<T> 没有 AST 声明，以合成表自身作为统一身份
            return m_types.get(canon).genericBaseName == "Boxed" ? symDeclOf(&m_autoBoxedClasses) : INVALID_SYM_DECL_ID;
        }
        return sit->second.astDecl->typeParams.empty() ? INVALID_SYM_DECL_ID : symDeclOf(sit->second.astDecl);
    }
    if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end() && iit->second.astDecl != nullptr && !iit->second.astDecl->typeParams.empty()) {
        return symDeclOf(iit->second.astDecl);
    }
    return INVALID_SYM_DECL_ID;
}

SymDeclScope TypeChecker::currentSymDeclScope() const {
    SymDeclScope scope;
    scope.reserve(m_symTypeParamStack.size());
    for (const auto& sc : m_symTypeParamStack) {
        if (sc.frame.decl != INVALID_SYM_DECL_ID) {
            scope.push_back(sc.frame);
        }
    }
    return scope;
}

std::string TypeChecker::symDeclMangleOf(TypeId tid) const {
    const TypeInfo& ti = m_types.get(tid);
    if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        return "std.Array";
    }
    if (ti.genericBaseName.empty()) {
        return {};
    }
    return TypeTable::stripPrivateFileTag(!ti.genericDeclMangle.empty() ? ti.genericDeclMangle : (!ti.mangleName.empty() ? ti.mangleName.substr(0, ti.mangleName.find('$')) : ti.genericBaseName));
}

TypeId TypeChecker::findCanonBySymDecl(const std::string& declMangle) {
    if (auto it = m_symDeclCanonCache.find(declMangle); it != m_symDeclCanonCache.end()) {
        return it->second;
    }
    for (const auto* order : {&m_typeOrder, &m_ifaceOrder}) {
        for (TypeId tid : *order) {
            const TypeId c = m_types.canonicalOf(tid);
            if (symDeclMangleOf(c) == declMangle) {
                // 同一声明的各实例共享同一组声明级父接口，首个实例即可代表；注册表只追加，结果稳定
                m_symDeclCanonCache.emplace(declMangle, c);
                return c;
            }
        }
    }
    return INVALID_TYPE_ID;
}

SymTypeId TypeChecker::resolveSymTypeName(const AstTypeName& tn, const std::string& file) {
    std::unordered_map<std::string, SymTypeId> emptyAlias;
    std::unordered_set<const AstTypeAliasDecl*> activeAliases;
    return resolveSymTypeNameImpl(tn, file, emptyAlias, activeAliases);
}

SymTypeId TypeChecker::resolveSymTypeNameImpl(const AstTypeName& tn, const std::string& file, const std::unordered_map<std::string, SymTypeId>& aliasBindings, std::unordered_set<const AstTypeAliasDecl*>& activeAliases) {
    auto wrapNull = [&](SymTypeId base) -> SymTypeId {
        if (!tn.isNullable || !m_symTypes.isValid(base)) {
            return base;
        }
        const auto& n = m_symTypes.get(base);
        if (n.kind == SymTypeKind::Concrete && n.concreteType == m_types.nothingType()) {
            return m_symTypes.internConcreteLeaf(m_types.nullableNothingType());
        }
        return m_symTypes.internNullable(base);
    };
    // 别名目标只能引用别名自身的形参；使用处的同名形参不可见，否则既会错配来源，也会写坏按声明缓存的结果
    auto resolveAliasTarget = [&](const TypeAliasInfo& alias, const std::unordered_map<std::string, SymTypeId>& bindings) {
        SymEnvironment aliasEnv(*this, {}, m_symTypeActive);
        return resolveSymTypeNameImpl(alias.decl->targetType, alias.sourceFile, bindings, activeAliases);
    };

    if (!tn.precomputedLogicalSig.empty()) {
        TypeId preTid = resolveLogicalTypeSignature(tn.precomputedLogicalSig, file);
        if (m_types.isValid(preTid)) {
            return wrapNull(independentConcreteSym(preTid));
        }
    }

    if (tn.isReceiverFuncType) {
        SymTypeId recv = tn.receiverType ? resolveSymTypeNameImpl(*tn.receiverType, file, aliasBindings, activeAliases) : INVALID_SYM_TYPE_ID;
        if (!m_symTypes.isValid(recv)) {
            return INVALID_SYM_TYPE_ID;
        }
        std::vector<SymTypeId> ps;
        ps.reserve(1u + tn.funcParamTypes.size());
        ps.push_back(recv);
        for (const auto& ptn : tn.funcParamTypes) {
            SymTypeId sp = resolveSymTypeNameImpl(ptn, file, aliasBindings, activeAliases);
            if (!m_symTypes.isValid(sp)) {
                return INVALID_SYM_TYPE_ID;
            }
            ps.push_back(sp);
        }
        SymTypeId ret = tn.funcReturnType ? resolveSymTypeNameImpl(*tn.funcReturnType, file, aliasBindings, activeAliases) : m_symTypes.internConcreteLeaf(m_types.unitType());
        return wrapNull(m_symTypes.internFunction(true, ps, ret, tn.isSuspend));
    }

    if (tn.isFuncType) {
        std::vector<SymTypeId> ps;
        ps.reserve(tn.funcParamTypes.size());
        for (const auto& ptn : tn.funcParamTypes) {
            SymTypeId sp = resolveSymTypeNameImpl(ptn, file, aliasBindings, activeAliases);
            if (!m_symTypes.isValid(sp)) {
                return INVALID_SYM_TYPE_ID;
            }
            ps.push_back(sp);
        }
        SymTypeId ret = tn.funcReturnType ? resolveSymTypeNameImpl(*tn.funcReturnType, file, aliasBindings, activeAliases) : m_symTypes.internConcreteLeaf(m_types.unitType());
        return wrapNull(m_symTypes.internFunction(false, ps, ret, tn.isSuspend));
    }

    if (tn.name == "InlineArray") {
        if (tn.typeArgs.size() != 1u || !tn.arrayLenExpr) {
            return INVALID_SYM_TYPE_ID;
        }
        SymTypeId elem = resolveSymTypeNameImpl(tn.typeArgs[0], file, aliasBindings, activeAliases);
        ConstVal lenVal;
        if (!m_symTypes.isValid(elem) || !evalConstExpr(*tn.arrayLenExpr, m_types.intType(), lenVal, file) || lenVal.kind != ConstVal::Kind::Int) {
            return INVALID_SYM_TYPE_ID;
        }
        int32_t n = static_cast<int32_t>(static_cast<uint32_t>(lenVal.intBits));
        return n >= 1 ? wrapNull(m_symTypes.internInlineArray(elem, static_cast<uint32_t>(n))) : INVALID_SYM_TYPE_ID;
    }

    if (tn.name == "RawArray") {
        if (tn.typeArgs.size() != 1u || tn.arrayLenExpr != nullptr) {
            return INVALID_SYM_TYPE_ID;
        }
        SymTypeId elem = resolveSymTypeNameImpl(tn.typeArgs[0], file, aliasBindings, activeAliases);
        return m_symTypes.isValid(elem) ? wrapNull(m_symTypes.internRawArray(elem)) : INVALID_SYM_TYPE_ID;
    }

    if (tn.name == "AnyValue") {
        return INVALID_SYM_TYPE_ID;
    }
    if (tn.name == "Nothing" && tn.isNullable) {
        return INVALID_SYM_TYPE_ID;
    }

    if (tn.typeArgs.empty() && tn.arrayLenExpr == nullptr) {
        if (auto ait = aliasBindings.find(tn.name); ait != aliasBindings.end()) {
            return wrapNull(ait->second);
        }
        if (SymTypeId tp = lookupSymTypeParam(tn.name); m_symTypes.isValid(tp)) {
            return wrapNull(tp);
        }
    }

    if (!tn.typeArgs.empty()) {
        // 泛型 typealias：无深度截断递归展开（以活跃声明集合防环），保留外层形参来源
        if (const auto* tai = lookupTypeAliasInfo(tn.name, file); tai != nullptr && tai->decl != nullptr && !tai->decl->typeParams.empty()) {
            if (tai->decl->typeParams.size() != tn.typeArgs.size() || !activeAliases.insert(tai->decl).second) {
                return INVALID_SYM_TYPE_ID;
            }
            std::unordered_map<std::string, SymTypeId> innerAlias;
            bool ok = true;
            for (size_t i = 0; i < tn.typeArgs.size(); ++i) {
                SymTypeId arg = resolveSymTypeNameImpl(tn.typeArgs[i], file, aliasBindings, activeAliases);
                if (!m_symTypes.isValid(arg)) {
                    ok = false;
                    break;
                }
                innerAlias.emplace(tai->decl->typeParams[i].name, arg);
            }
            SymTypeId res = ok ? resolveAliasTarget(*tai, innerAlias) : INVALID_SYM_TYPE_ID;
            activeAliases.erase(tai->decl);
            return wrapNull(res);
        }
        if (const GenericTypeTemplate* tmpl = lookupGenericTypeTemplate(tn.name, file); tmpl != nullptr) {
            std::vector<SymTypeId> args;
            args.reserve(tn.typeArgs.size());
            for (const auto& ta : tn.typeArgs) {
                SymTypeId sa = resolveSymTypeNameImpl(ta, file, aliasBindings, activeAliases);
                if (!m_symTypes.isValid(sa)) {
                    return INVALID_SYM_TYPE_ID;
                }
                args.push_back(sa);
            }
            if (tmpl->name == "Array" && tmpl->ownerModule == "std" && args.size() == 1u) {
                return wrapNull(m_symTypes.internBuiltinArray(args[0]));
            }
            std::string declMangle = tmpl->ownerNamespace.empty() ? tmpl->name : (tmpl->ownerNamespace + "." + tmpl->name);
            return wrapNull(m_symTypes.internGeneric(declMangle, args));
        }
        if (tn.name == "Boxed" && tn.typeArgs.size() == 1u) {
            SymTypeId vt = resolveSymTypeNameImpl(tn.typeArgs[0], file, aliasBindings, activeAliases);
            return m_symTypes.isValid(vt) ? wrapNull(m_symTypes.internGeneric("Boxed", {vt})) : INVALID_SYM_TYPE_ID;
        }
        return INVALID_SYM_TYPE_ID;
    }

    if (lookupGenericTypeTemplate(tn.name, file) != nullptr) {
        return INVALID_SYM_TYPE_ID;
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
        return wrapNull(m_symTypes.internConcreteLeaf(builtin));
    }
    if (const auto* tai = lookupTypeAliasInfo(tn.name, file); tai != nullptr && tai->decl != nullptr && tai->decl->typeParams.empty()) {
        if (auto cit = m_symTypeAliasCache.find(tai->decl); cit != m_symTypeAliasCache.end()) {
            return wrapNull(cit->second);
        }
        if (!activeAliases.insert(tai->decl).second) {
            return INVALID_SYM_TYPE_ID;
        }
        SymTypeId res = resolveAliasTarget(*tai, {});
        activeAliases.erase(tai->decl);
        if (m_symTypes.isValid(res)) {
            m_symTypeAliasCache.emplace(tai->decl, res);
        }
        return wrapNull(res);
    }
    TypeId found = lookupNamedType(tn.name, file);
    if (found != INVALID_TYPE_ID) {
        return wrapNull(concreteSym(found));
    }
    return INVALID_SYM_TYPE_ID;
}

SymTypeId TypeChecker::commonBranchSymType(SymTypeId sa, SymTypeId sb, TypeId concreteCommon) {
    if (!m_symTypeActive) {
        return concreteSym(concreteCommon);
    }
    if (!m_symTypes.isValid(sa) || !m_symTypes.isValid(sb)) {
        return m_symTypes.unknown();
    }
    if (sa == sb) {
        return sa;
    }
    const auto& na = m_symTypes.get(sa);
    const auto& nb = m_symTypes.get(sb);
    if (na.kind == SymTypeKind::Concrete && na.concreteType == m_types.nothingType()) {
        return sb;
    }
    if (nb.kind == SymTypeKind::Concrete && nb.concreteType == m_types.nothingType()) {
        return sa;
    }
    if (na.kind == SymTypeKind::Concrete && na.concreteType == m_types.nullableNothingType()) {
        return m_symTypes.internNullable(sb);
    }
    if (nb.kind == SymTypeKind::Concrete && nb.concreteType == m_types.nullableNothingType()) {
        return m_symTypes.internNullable(sa);
    }
    if (m_symTypes.containsUnknown(sa) || m_symTypes.containsUnknown(sb)) {
        return m_symTypes.unknown();
    }
    if (m_symTypes.containsInstDependent(sa) || m_symTypes.containsInstDependent(sb)) {
        return m_symTypes.instDependent();
    }
    // 同一形参的去空、原样与可空分支可精确合并为其中最宽的一个（A? 宽于 A，A 宽于去空的 A），避免丢失形参来源
    if (m_symTypes.isSameCore(sa, sb)) {
        return m_symTypes.wider(sa, sb);
    }
    if (m_symTypes.dependsOnTypeParam(sa) || m_symTypes.dependsOnTypeParam(sb)) {
        return m_symTypes.instDependent();
    }
    return m_types.isValid(concreteCommon) ? concreteSym(concreteCommon) : m_symTypes.unknown();
}

bool TypeChecker::isAnyArgSymParamDependent(const std::vector<SymTypeId>& argSyms) const {
    for (SymTypeId s : argSyms) {
        if (m_symTypes.dependsOnTypeParam(s) || m_symTypes.containsUnproven(s)) {
            return true;
        }
    }
    return false;
}

bool TypeChecker::canSymArgOverlapParam(SymTypeId argSym, TypeId expectedParamType) const {
    if (!m_symTypes.isValid(argSym) || !m_types.isValid(expectedParamType)) {
        return true;
    }
    if (m_symTypes.isInstDependent(argSym) || m_symTypes.isUnknown(argSym)) {
        return true;
    }
    const auto& n = m_symTypes.get(argSym);
    switch (n.kind) {
    case SymTypeKind::Concrete:
        return n.concreteType == expectedParamType || m_types.isSubtype(n.concreteType, expectedParamType);
    case SymTypeKind::TypeParam: {
        // 严格依据形参声明上界判断重叠性，绝不使用当前触发实例的具体实参（保证与实例化顺序无关）
        const std::vector<const AstTypeName*>* boundAsts = nullptr;
        std::string boundFile;
        TypeId boundTid = INVALID_TYPE_ID;
        for (size_t si = m_symTypeParamStack.size(); si > 0u; --si) {
            const auto& sc = m_symTypeParamStack[si - 1u];
            for (const auto& [pname, psym] : sc.bindings) {
                if (psym == argSym) {
                    if (auto bit = sc.declBounds.find(pname); bit != sc.declBounds.end()) {
                        boundTid = bit->second;
                    }
                    if (auto fit = sc.declFiles.find(pname); fit != sc.declFiles.end()) {
                        boundFile = fit->second;
                    }
                    if (auto ait = sc.declBoundAsts.find(pname); ait != sc.declBoundAsts.end()) {
                        boundAsts = &ait->second;
                    }
                    break;
                }
            }
            if (boundAsts != nullptr || m_types.isValid(boundTid)) {
                break;
            }
        }
        (void)boundFile;
        TypeId expUnwrap = m_types.unwrapNullable(expectedParamType);
        bool hasAnyValue = false;
        bool hasAnyRef = false;
        if (boundAsts != nullptr) {
            for (const AstTypeName* btn : *boundAsts) {
                if (btn == nullptr) {
                    continue;
                }
                if (btn->name == "AnyValue" && btn->typeArgs.empty() && !btn->isFuncType) {
                    hasAnyValue = true;
                } else if (btn->name == "AnyRef" && btn->typeArgs.empty() && !btn->isFuncType) {
                    hasAnyRef = true;
                }
            }
        }
        if (hasAnyValue) {
            const TypeInfo& eti = m_types.get(expUnwrap);
            if (m_types.isReference(expUnwrap) && eti.kind != TypeKind::Interface) {
                return false;
            }
            return true;
        }
        if (hasAnyRef && !m_types.isValid(boundTid)) {
            return m_types.isReference(expUnwrap);
        }
        if (!m_types.isValid(boundTid)) {
            // 无约束形参可实例化为任意值或引用类型
            return true;
        }
        TypeId bUnwrap = m_types.unwrapNullable(boundTid);
        if (m_types.isReference(bUnwrap)) {
            if (!m_types.isReference(expUnwrap)) {
                return false;
            }
            if (bUnwrap == m_types.anyRefType() || expUnwrap == m_types.anyRefType()) {
                return true;
            }
            const TypeInfo& bti = m_types.get(bUnwrap);
            const TypeInfo& eti = m_types.get(expUnwrap);
            if (bti.kind == TypeKind::Interface || eti.kind == TypeKind::Interface) {
                return true;
            }
            return bUnwrap == expUnwrap || m_types.isSubtype(bUnwrap, expUnwrap) || m_types.isSubtype(expUnwrap, bUnwrap);
        }
        return bUnwrap == expUnwrap || m_types.isSubtype(bUnwrap, expUnwrap) || m_types.isSubtype(expUnwrap, bUnwrap);
    }
    case SymTypeKind::NonNull:
    case SymTypeKind::NullChecked:
        return canSymArgOverlapParam(n.elem, expectedParamType);
    case SymTypeKind::Nullable: {
        if (m_types.isNullable(expectedParamType)) {
            return canSymArgOverlapParam(n.elem, m_types.unwrapNullable(expectedParamType));
        }
        return m_types.isReference(expectedParamType) ? canSymArgOverlapParam(n.elem, expectedParamType) : false;
    }
    case SymTypeKind::InlineArray: {
        const TypeInfo& eti = m_types.get(m_types.unwrapNullable(expectedParamType));
        return eti.kind == TypeKind::InlineArray && eti.arrayLen == n.arrayLen && canSymArgOverlapParam(n.elem, eti.elemType);
    }
    case SymTypeKind::Range: {
        const TypeInfo& eti = m_types.get(m_types.unwrapNullable(expectedParamType));
        return eti.kind == TypeKind::Range && canSymArgOverlapParam(n.elem, eti.elemType);
    }
    case SymTypeKind::RawArray: {
        const TypeInfo& eti = m_types.get(m_types.unwrapNullable(expectedParamType));
        return eti.kind == TypeKind::RawArray && canSymArgOverlapParam(n.elem, eti.elemType);
    }
    case SymTypeKind::BuiltinArray: {
        TypeId eu = m_types.unwrapNullable(expectedParamType);
        const TypeInfo& eti = m_types.get(eu);
        if (eu == m_types.anyRefType() || eti.kind == TypeKind::Interface) {
            return true;
        }
        return eti.kind == TypeKind::Class && eti.isBuiltinArray && canSymArgOverlapParam(n.elem, m_types.builtinArrayElemType(eu));
    }
    case SymTypeKind::Function: {
        TypeId eu = m_types.unwrapNullable(expectedParamType);
        const TypeInfo& eti = m_types.get(eu);
        if (eu == m_types.anyRefType() || eti.kind == TypeKind::Interface) {
            return true;
        }
        if (eti.kind != TypeKind::Function || eti.isReceiverFunc != n.isReceiverFunc || eti.isSuspend != n.isSuspendFunc || eti.funcParamTypes.size() != n.args.size()) {
            return false;
        }
        for (size_t i = 0; i < n.args.size(); ++i) {
            if (!canSymArgOverlapParam(n.args[i], eti.funcParamTypes[i])) {
                return false;
            }
        }
        return canSymArgOverlapParam(n.ret, eti.funcReturnType);
    }
    case SymTypeKind::Generic: {
        TypeId eu = m_types.unwrapNullable(expectedParamType);
        const TypeInfo& eti = m_types.get(eu);
        if (eu == m_types.anyRefType() || eti.kind == TypeKind::Interface) {
            return true;
        }
        std::string expBase = !eti.genericDeclMangle.empty() ? eti.genericDeclMangle : (!eti.mangleName.empty() ? eti.mangleName.substr(0, eti.mangleName.find('$')) : eti.genericBaseName);
        expBase = TypeTable::stripPrivateFileTag(expBase);
        if (eti.genericBaseName.empty() || expBase != n.declMangle || eti.genericDisplayArgs.size() != n.args.size()) {
            return false;
        }
        for (size_t i = 0; i < n.args.size(); ++i) {
            if (!canSymArgOverlapParam(n.args[i], eti.genericDisplayArgs[i])) {
                return false;
            }
        }
        return true;
    }
    default:
        return true;
    }
}

static void collectTypeParamNames(const AstTypeName& pattern, const std::unordered_set<std::string>& params, std::unordered_set<std::string>& out) {
    if (!pattern.isFuncType && !pattern.isReceiverFuncType && pattern.typeArgs.empty() && params.contains(pattern.name)) {
        out.insert(pattern.name);
    }
    for (const auto& arg : pattern.typeArgs) {
        collectTypeParamNames(arg, params, out);
    }
    for (const auto& param : pattern.funcParamTypes) {
        collectTypeParamNames(param, params, out);
    }
    if (pattern.receiverType) {
        collectTypeParamNames(*pattern.receiverType, params, out);
    }
    if (pattern.funcReturnType) {
        collectTypeParamNames(*pattern.funcReturnType, params, out);
    }
}

void TypeChecker::unifySymTypeName(const AstTypeName& pattern, SymTypeId actualSym, const std::string& file, const std::unordered_set<std::string>& paramSet, std::unordered_map<std::string, SymTypeId>& inferred,
                                   std::unordered_set<const AstTypeAliasDecl*>& activeAliases) {
    // 每一步递归都使模式变小，别名展开则由 activeAliases 防环，因此不需要另按实际类型去重
    if (!m_symTypes.isValid(actualSym)) {
        if (!pattern.isFuncType && !pattern.isReceiverFuncType && pattern.typeArgs.empty() && pattern.arrayLenExpr == nullptr && paramSet.contains(pattern.name)) {
            inferred[pattern.name] = m_symTypes.unknown();
        }
        return;
    }
    auto mergeBinding = [&](const std::string& pname, SymTypeId cand) {
        if (!m_symTypes.isValid(cand)) {
            inferred[pname] = m_symTypes.unknown();
            return;
        }
        auto it = inferred.find(pname);
        if (it == inferred.end()) {
            inferred.emplace(pname, cand);
            return;
        }
        if (it->second == cand) {
            return;
        }
        SymTypeId merged = commonBranchSymType(it->second, cand, INVALID_TYPE_ID);
        it->second = m_symTypes.isValid(merged) ? merged : m_symTypes.unknown();
    };

    const SymTypeNode actualNode = m_symTypes.get(actualSym);
    if (actualNode.kind == SymTypeKind::Sam) {
        unifySymTypeName(pattern, actualNode.elem, file, paramSet, inferred, activeAliases);
        return;
    }

    if (pattern.isNullable && actualNode.kind == SymTypeKind::Concrete && actualNode.concreteType == m_types.nullableNothingType()) {
        return;
    }
    if (pattern.isNullable) {
        // 模式 Z? 中的 Z 只取去空后的部分；实参自身可能绑定可空类型时须保留去空标记
        AstTypeName innerPat = pattern;
        innerPat.isNullable = false;
        unifySymTypeName(innerPat, m_symTypes.nonNull(actualSym), file, paramSet, inferred, activeAliases);
        return;
    }

    // 形参匹配：直接保留调用方符号类型来源（含形参、嵌套泛型、可空、函数及 Unknown/InstDependent）
    if (!pattern.isFuncType && !pattern.isReceiverFuncType && pattern.typeArgs.empty() && pattern.arrayLenExpr == nullptr && paramSet.contains(pattern.name)) {
        mergeBinding(pattern.name, actualSym);
        return;
    }

    // 实参给不出对应结构时，模式中的每个形参都失去来源，不得静默忽略
    auto markAll = [&](SymTypeId mark) {
        std::unordered_set<std::string> mentioned;
        collectTypeParamNames(pattern, paramSet, mentioned);
        for (const auto& pname : mentioned) {
            mergeBinding(pname, mark);
        }
    };
    // 展平 typealias，避免别名包装丢失内层形参位置；别名目标只认别名自身的形参，不得被同名的被调形参捕获
    if (!pattern.isFuncType && !pattern.isReceiverFuncType && pattern.arrayLenExpr == nullptr) {
        if (const auto* tai = lookupTypeAliasInfo(pattern.name, file); tai != nullptr && tai->decl != nullptr && tai->decl->typeParams.size() == pattern.typeArgs.size()) {
            const auto& aliasParams = tai->decl->typeParams;
            if (aliasParams.empty()) {
                return;
            }
            if (!activeAliases.insert(tai->decl).second) {
                markAll(m_symTypes.unknown());
                return;
            }
            std::unordered_set<std::string> aliasNames;
            for (const auto& ap : aliasParams) {
                aliasNames.insert(ap.name);
            }
            std::unordered_map<std::string, SymTypeId> aliasArgs;
            unifySymTypeName(tai->decl->targetType, actualSym, tai->sourceFile, aliasNames, aliasArgs, activeAliases);
            activeAliases.erase(tai->decl);
            for (size_t i = 0; i < aliasParams.size(); ++i) {
                if (auto ait = aliasArgs.find(aliasParams[i].name); ait != aliasArgs.end()) {
                    unifySymTypeName(pattern.typeArgs[i], ait->second, file, paramSet, inferred, activeAliases);
                }
            }
            return;
        }
    }

    if (actualNode.kind == SymTypeKind::Unknown || actualNode.kind == SymTypeKind::InstDependent) {
        markAll(actualSym);
        return;
    }
    // Nothing 与 null 对任何结构都不构成约束
    if (actualNode.kind == SymTypeKind::Concrete && (actualNode.concreteType == m_types.nothingType() || actualNode.concreteType == m_types.nullableNothingType())) {
        return;
    }

    auto unifyElem = [&](SymTypeKind kind) {
        if (actualNode.kind == kind) {
            unifySymTypeName(pattern.typeArgs[0], actualNode.elem, file, paramSet, inferred, activeAliases);
        } else {
            markAll(m_symTypes.unknown());
        }
    };
    if (pattern.isFuncType || pattern.isReceiverFuncType) {
        // 接收者函数类型的符号形参首位是接收者
        std::vector<const AstTypeName*> patParams;
        if (pattern.isReceiverFuncType && pattern.receiverType) {
            patParams.push_back(pattern.receiverType.get());
        }
        for (const auto& pt : pattern.funcParamTypes) {
            patParams.push_back(&pt);
        }
        if (actualNode.kind != SymTypeKind::Function || actualNode.isSuspendFunc != pattern.isSuspend || actualNode.args.size() != patParams.size()) {
            markAll(m_symTypes.unknown());
            return;
        }
        for (size_t i = 0; i < patParams.size(); ++i) {
            unifySymTypeName(*patParams[i], actualNode.args[i], file, paramSet, inferred, activeAliases);
        }
        if (pattern.funcReturnType) {
            unifySymTypeName(*pattern.funcReturnType, actualNode.ret, file, paramSet, inferred, activeAliases);
        }
        return;
    }
    if (pattern.typeArgs.empty()) {
        return;
    }
    if (pattern.typeArgs.size() == 1u && pattern.name == "InlineArray") {
        unifyElem(SymTypeKind::InlineArray);
        return;
    }
    if (pattern.typeArgs.size() == 1u && pattern.name == "RawArray") {
        unifyElem(SymTypeKind::RawArray);
        return;
    }
    if (pattern.typeArgs.size() == 1u && pattern.name == "Range") {
        unifyElem(SymTypeKind::Range);
        return;
    }

    const GenericTypeTemplate* tmpl = lookupGenericTypeTemplate(pattern.name, file);
    const std::string patBase = TypeTable::stripPrivateFileTag(tmpl == nullptr ? pattern.name : (tmpl->ownerNamespace.empty() ? tmpl->name : (tmpl->ownerNamespace + "." + tmpl->name)));
    // 沿实际类型的父接口符号列表向上匹配（如 ArrayList<A> 匹配 List<Z>）
    std::vector<SymTypeId> declArgs;
    if (!extractSymArgsByDecl(actualSym, patBase, declArgs) || declArgs.size() != pattern.typeArgs.size()) {
        markAll(m_symTypes.unknown());
        return;
    }
    for (size_t i = 0; i < declArgs.size(); ++i) {
        unifySymTypeName(pattern.typeArgs[i], declArgs[i], file, paramSet, inferred, activeAliases);
    }
}

std::vector<std::pair<uint32_t, SymTypeId>> TypeChecker::collectArgSyms(const SymCallSite& site, const std::vector<HirCallArgInit>& callArgs) {
    std::vector<std::pair<uint32_t, SymTypeId>> out;
    out.reserve(callArgs.size());
    for (const auto& ca : callArgs) {
        // 默认实参由声明自身给出，不参与调用方的类型推断
        if (ca.paramIndex < site.paramOffset || ca.defaultSlot.has_value()) {
            continue;
        }
        const uint32_t pi = ca.paramIndex - site.paramOffset;
        if (site.params == nullptr || pi >= site.params->size()) {
            continue;
        }
        SymTypeId as = ca.value ? symTypeOf(*ca.value) : m_symTypes.unknown();
        if ((*site.params)[pi].isVararg) {
            // vararg 实参已收集为容器，声明类型写的是元素
            const SymTypeNode& n = m_symTypes.get(as);
            as = n.kind == SymTypeKind::BuiltinArray ? n.elem : ((n.kind == SymTypeKind::Generic && n.args.size() == 1u) ? n.args[0] : (m_symTypes.isInstDependent(as) ? as : m_symTypes.unknown()));
        }
        out.emplace_back(pi, as);
    }
    return out;
}

std::vector<SymTypeId> TypeChecker::inferSymTypeArgs(const SymCallSite& site, const std::vector<std::pair<uint32_t, SymTypeId>>& argSyms, bool forArguments) {
    std::vector<SymTypeId> out;
    if (site.typeParams == nullptr) {
        return out;
    }
    const auto& tps = *site.typeParams;
    out.reserve(tps.size());
    if (site.explicitTypeArgs != nullptr && site.explicitTypeArgs->size() == tps.size()) {
        for (const auto& ta : *site.explicitTypeArgs) {
            const SymTypeId ts = resolveSymTypeName(ta, m_currentFile);
            out.push_back(m_symTypes.isValid(ts) ? ts : m_symTypes.unknown());
        }
        return out;
    }
    std::unordered_set<std::string> paramSet;
    for (const auto& tp : tps) {
        paramSet.insert(tp.name);
    }
    std::unordered_map<std::string, SymTypeId> inferred;
    auto unify = [&](const AstTypeName& pattern, SymTypeId actual, std::unordered_map<std::string, SymTypeId>& into) {
        std::unordered_set<const AstTypeAliasDecl*> activeAliases;
        unifySymTypeName(pattern, m_symTypes.isValid(actual) ? actual : m_symTypes.unknown(), site.declFile, paramSet, into, activeAliases);
    };
    if (site.receiverAst != nullptr) {
        unify(*site.receiverAst, site.recvSym, inferred);
    }
    for (const auto& [pi, sym] : argSyms) {
        unify((*site.params)[pi].type, sym, inferred);
    }
    if (forArguments) {
        for (const auto& [pi, sym] : site.lambdaSyms) {
            unify((*site.params)[pi].type, sym, inferred);
        }
    }
    std::unordered_map<std::string, SymTypeId> expected;
    std::unordered_set<std::string> expectedNames;
    if (site.returnAst != nullptr && m_types.isValid(site.expectedType)) {
        collectTypeParamNames(*site.returnAst, paramSet, expectedNames);
        unify(*site.returnAst, site.expectedSym, expected);
    }
    for (size_t i = 0; i < tps.size(); ++i) {
        const std::string& name = tps[i].name;
        auto it = inferred.find(name);
        SymTypeId sym = it != inferred.end() ? it->second : INVALID_SYM_TYPE_ID;
        // 检查实参时形参的类型已经计入期望类型，期望可能放宽推断结果，须一并合并；若期望为更宽的父接口（如 List<A> 对 ArrayList<T>）导致无法反推，不得用 Unknown 冲掉已由实参证出的来源
        if (expectedNames.contains(name) && (!m_symTypes.isValid(sym) || (forArguments && (!expected.contains(name) || !m_symTypes.containsUnknown(expected.at(name)))))) {
            auto eit = expected.find(name);
            const SymTypeId es = eit != expected.end() ? eit->second : m_symTypes.unknown();
            sym = m_symTypes.isValid(sym) ? commonBranchSymType(sym, es, INVALID_TYPE_ID) : es;
        }
        if (!m_symTypes.isValid(sym)) {
            // 没有实参参与推断时，仅当推断出的具体类型与外层形参无关才可采信；已有实参但来源未证时不得改用具体类型
            sym = independentConcreteSym(i < site.inferredTypeArgs.size() ? site.inferredTypeArgs[i] : INVALID_TYPE_ID);
        }
        out.push_back(sym);
    }
    return out;
}

SymTypeSubst TypeChecker::makeCallSubst(const SymCallSite& site, SymTypeId memberSym, std::vector<SymTypeId> typeArgs) {
    SymTypeSubst subst = makeOwnerSubst(memberSym, site.recvSym, site.ownerCanon);
    subst.bind(symDeclOf(site.decl), std::move(typeArgs));
    return subst;
}

TypeChecker::PrecheckedArgs TypeChecker::precheckArgs(const std::vector<AstCallArgView>& argViews, ArgumentCheck mode, std::span<const TypeId> expected) {
    PrecheckedArgs out;
    out.types.assign(argViews.size(), INVALID_TYPE_ID);
    const bool infer = mode == ArgumentCheck::Inference || mode == ArgumentCheck::InferenceWithReferences;
    const bool tentative = mode != ArgumentCheck::Overload;
    if (infer)
        out.syms.assign(argViews.size(), INVALID_SYM_TYPE_ID);
    if (tentative)
        out.hadError.assign(argViews.size(), false);
    // 预检按实参顺序观察智能转换，正式检查仍须从调用前的状态开始
    auto savedCasts = m_state.smartCasts;
    for (size_t i = 0; i < argViews.size(); ++i) {
        const AstExpr* value = argViews[i].value;
        using K = AstExpr::Kind;
        if (!value || value->kind == K::Lambda || (infer ? value->kind == K::NullLit : value->kind == K::IntLit || value->kind == K::FloatLit))
            continue;
        const size_t savedErrs = m_diag.items().size();
        const size_t savedFunctionErrors = m_checkedFunctionErrors;
        if (value->kind == K::FuncRef && mode != ArgumentCheck::InferenceWithReferences) {
            if (value->hasQualifier && value->object) {
                if (out.receivers.empty())
                    out.receivers.resize(argViews.size());
                std::string path;
                const GenericTypeTemplate* generic = nullptr;
                auto type = namedReferenceReceiver(*value, path, generic);
                if (m_types.isValid(type) || generic)
                    out.receivers[i] = {type, true};
                else
                    out.receivers[i].type = checkExpr(*value->object, INVALID_TYPE_ID, false)->type;
                if (tentative && m_checkedFunctionErrors == savedFunctionErrors)
                    m_diag.truncate(savedErrs);
            }
            continue;
        }
        // 展开实参先按自身的容器类型检查，元素类型在重载评分时核对
        const TypeId target = expected.empty() || argViews[i].isSpread ? INVALID_TYPE_ID : expected[i];
        // 试配只读取内联形参的类型，转发资格在选定声明后按实际形参模式检查
        auto hir = mode == ArgumentCheck::OverloadWithFallback && value->kind == K::Ident ? checkArgumentValue(*value, target, INVALID_SYM_TYPE_ID, {}, InlineArgMode::Direct) : checkExpr(*value, target, false);
        if (!tentative) {
            out.types[i] = hir->type;
        } else if (m_diag.items().size() == savedErrs && m_types.isValid(hir->type)) {
            out.types[i] = hir->type;
            if (infer && m_symTypeActive) {
                out.syms[i] = symTypeOf(*hir);
            }
        } else {
            out.hadError[i] = true;
            if (m_checkedFunctionErrors == savedFunctionErrors)
                m_diag.truncate(savedErrs);
        }
    }
    m_state.smartCasts = std::move(savedCasts);
    return out;
}

TypeChecker::SymCallSite TypeChecker::makeFuncCallSite(const GenericFuncTemplate& tmpl, const AstExpr& expr, TypeId expectedType, SymTypeId recvSym) {
    const AstFuncDecl& decl = *tmpl.astDecl;
    SymCallSite site;
    site.decl = &decl;
    site.typeParams = &decl.typeParams;
    site.params = &decl.params;
    site.receiverAst = decl.hasReceiver ? &decl.receiverType : nullptr;
    site.returnAst = decl.hasReturnType ? &decl.returnType : nullptr;
    site.declFile = tmpl.sourceFile;
    site.explicitTypeArgs = &expr.callTypeArgs;
    site.expectedType = expectedType;
    site.recvSym = recvSym;
    site.ownerCanon = m_types.canonicalOf(tmpl.ownerStructType);
    site.paramOffset = receiverSlotCount(decl, m_types.isValid(tmpl.ownerStructType));
    return site;
}

SymTypeId TypeChecker::trialLambdaSym(SymCallSite site, const std::vector<AstCallArgView>& argViews, const PrecheckedArgs& preArgs, const GenericFuncTemplate& tmpl, const AstTypeName& lambdaType) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    prepareCallSite(site, argViews, preArgs);
    std::vector<SymTypeParamScope> scopes;
    if (m_types.isValid(site.ownerCanon)) {
        if (const auto it = m_structs.find(site.ownerCanon); it != m_structs.end() && it->second.astDecl != nullptr) {
            scopes.push_back(makeTypeSymParamScope(*it->second.astDecl, it->second.sourceFile, true));
        }
    }
    scopes.push_back(makeFuncSymParamScope(*tmpl.astDecl, tmpl.sourceFile));
    SymTypeId sym = INVALID_SYM_TYPE_ID;
    {
        const SymEnvironment calleeEnv(*this, std::move(scopes), true);
        sym = resolveSymTypeName(lambdaType, tmpl.sourceFile);
    }
    return m_symTypes.isValid(sym) ? confineSymType(m_symTypes.substitute(sym, makeCallSubst(site, sym, site.expectedTypeArgs))) : m_symTypes.unknown();
}

void TypeChecker::prepareCallSite(SymCallSite& site, const std::vector<AstCallArgView>& argViews, const PrecheckedArgs& preArgs) {
    if (!m_symTypeActive || site.typeParams == nullptr) {
        return;
    }
    site.expectedSym = expectedSymOf(site.expectedType);
    const size_t paramCount = site.params != nullptr ? site.params->size() : 0u;
    size_t varargIdx = paramCount;
    for (size_t pi = 0; pi < paramCount; ++pi) {
        if ((*site.params)[pi].isVararg) {
            varargIdx = pi;
            break;
        }
    }
    for (size_t ai = 0; ai < argViews.size(); ++ai) {
        const size_t pi = !site.params ? paramCount : genericParameter(argViews, ai, *site.params, varargIdx);
        if (pi >= paramCount || argViews[ai].value == nullptr) {
            continue;
        }
        if (ai < preArgs.syms.size() && m_symTypes.isValid(preArgs.syms[ai])) {
            // 展开实参的元素类型取决于其迭代协议，此处不作推断
            site.preArgSyms.emplace_back(static_cast<uint32_t>(pi), argViews[ai].isSpread ? m_symTypes.unknown() : preArgs.syms[ai]);
        }
    }
    site.expectedTypeArgs = inferSymTypeArgs(site, site.preArgSyms, true);
}

void TypeChecker::bindOwnerTypeParams(TypeId owner, SymTypeId recvSym, std::unordered_map<std::string, SymTypeId>& out) {
    if (!m_types.isValid(owner)) {
        return;
    }
    const TypeId canon = m_types.canonicalOf(owner);
    const AstTypeDecl* decl = nullptr;
    if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
        decl = sit->second.astDecl;
    } else if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
        decl = iit->second.astDecl;
    }
    if (decl == nullptr || decl->typeParams.empty()) {
        return;
    }
    std::vector<SymTypeId> args;
    extractSymArgsByDecl(recvSym, symDeclMangleOf(canon), args);
    for (size_t i = 0; i < decl->typeParams.size(); ++i) {
        out.emplace(decl->typeParams[i].name, i < args.size() ? args[i] : m_symTypes.unknown());
    }
}

CallArgSyms TypeChecker::callArgSymsOf(const SymCallSite& site) {
    CallArgSyms out;
    if (!m_symTypeActive) {
        return out;
    }
    out.params.reserve(site.paramSyms.size());
    for (SymTypeId ps : site.paramSyms) {
        out.params.push_back(m_symTypes.isValid(ps) ? confineSymType(m_symTypes.substitute(ps, makeCallSubst(site, ps, site.expectedTypeArgs))) : m_symTypes.unknown());
    }
    if (site.typeParams != nullptr) {
        for (size_t i = 0; i < site.typeParams->size(); ++i) {
            out.typeParams.emplace((*site.typeParams)[i].name, i < site.expectedTypeArgs.size() ? site.expectedTypeArgs[i] : m_symTypes.unknown());
        }
    }
    bindOwnerTypeParams(site.ownerCanon, site.recvSym, out.typeParams);
    return out;
}

CallArgSyms TypeChecker::callArgSymsOf(const FuncSig& sig, SymTypeId recvSym, const std::vector<TypeId>& paramTypes) {
    CallArgSyms out;
    if (!m_symTypeActive) {
        return out;
    }
    const bool hasThis = sig.isStructMethod || sig.isClassMethod;
    out.params.reserve(paramTypes.size());
    for (size_t i = 0; i < paramTypes.size(); ++i) {
        out.params.push_back(hasThis && i == 0u ? recvSym : memberSymType(i < sig.paramSymTypes.size() ? sig.paramSymTypes[i] : INVALID_SYM_TYPE_ID, recvSym, sig.ownerStructType, paramTypes[i]));
    }
    bindOwnerTypeParams(sig.ownerStructType, recvSym, out.typeParams);
    out.openDecl = m_types.isValid(sig.ownerStructType) && (m_types.get(sig.ownerStructType).isLocal || m_types.get(sig.ownerStructType).isAnonymous);
    return out;
}

CallArgSyms TypeChecker::slotArgSymsOf(const InterfaceMethodSig& slot, SymTypeId recvSym) {
    CallArgSyms out;
    out.suspendDefaults = slot.isSuspend;
    slot.applyVararg(out);
    if (!m_symTypeActive) {
        return out;
    }
    const auto& slots = m_interfaces.at(slot.declaringInterface).slotParamSymTypes;
    const std::vector<SymTypeId> declared = slot.slotIdx < slots.size() ? slots[slot.slotIdx] : std::vector<SymTypeId>{};
    out.params.push_back(recvSym);
    for (size_t i = 0; i < slot.paramTypes.size(); ++i) {
        out.params.push_back(memberSymType(i < declared.size() ? declared[i] : INVALID_SYM_TYPE_ID, recvSym, slot.declaringInterface, slot.paramTypes[i]));
    }
    bindOwnerTypeParams(slot.declaringInterface, recvSym, out.typeParams);
    return out;
}

bool TypeChecker::hasRivalByArity(const std::vector<const AstFuncDecl*>& candidates, const AstFuncDecl* chosen, size_t argCount) {
    return std::any_of(candidates.begin(), candidates.end(), [&](const AstFuncDecl* cand) {
        if (cand == nullptr || cand == chosen) {
            return false;
        }
        const bool hasVararg = std::any_of(cand->params.begin(), cand->params.end(), [](const AstParam& p) { return p.isVararg; });
        const auto required = static_cast<size_t>(std::count_if(cand->params.begin(), cand->params.end(), [](const AstParam& p) { return !p.isVararg && p.defaultValue == nullptr; }));
        return argCount >= required && (hasVararg || argCount <= cand->params.size());
    });
}

bool TypeChecker::extractSymArgsByDecl(SymTypeId sym, const std::string& declMangle, std::vector<SymTypeId>& outArgs) {
    outArgs.clear();
    if (!m_symTypes.isValid(sym) || declMangle.empty()) {
        return false;
    }
    const SymTypeNode n = m_symTypes.get(sym);
    // 在接收者声明登记的符号父接口中查找目标声明，并把接收者自身的形参替换为实参
    auto fromSupers = [&](TypeId canon, const std::vector<SymTypeId>& args) -> bool {
        const std::vector<SymTypeId>* supers = nullptr;
        if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
            supers = &sit->second.superIfaceSymTypes;
        } else if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
            supers = &iit->second.superIfaceSymTypes;
        }
        if (supers == nullptr) {
            return false;
        }
        for (SymTypeId supSym : *supers) {
            const SymTypeNode& sn = m_symTypes.get(supSym);
            if (sn.kind == SymTypeKind::Generic && sn.declMangle == declMangle) {
                const SymTypeId sub = m_symTypes.substitute(supSym, SymTypeSubst(symDeclOfType(canon), args));
                if (m_symTypes.get(sub).kind == SymTypeKind::Generic) {
                    outArgs = m_symTypes.get(sub).args;
                    return true;
                }
            }
        }
        return false;
    };
    switch (n.kind) {
    case SymTypeKind::Nullable:
    case SymTypeKind::NonNull:
    case SymTypeKind::NullChecked:
    case SymTypeKind::Sam:
        return extractSymArgsByDecl(n.elem, declMangle, outArgs);
    case SymTypeKind::BuiltinArray:
        if (declMangle == "std.Array") {
            outArgs = {n.elem};
            return true;
        }
        return fromSupers(findCanonBySymDecl("std.Array"), {n.elem});
    case SymTypeKind::Generic:
        if (n.declMangle == declMangle) {
            outArgs = n.args;
            return true;
        }
        return fromSupers(findCanonBySymDecl(n.declMangle), n.args);
    case SymTypeKind::Concrete:
        break;
    default:
        return false;
    }
    if (!m_types.isValid(n.concreteType)) {
        return false;
    }
    // 局部类型的父接口实参可能引用外层形参，必须先取声明时登记的符号类型，再退回已完全具体的接口实例
    const TypeId tid = m_types.canonicalOf(n.concreteType);
    if (fromSupers(tid, {})) {
        return true;
    }
    if (m_types.get(tid).isLocal || m_types.get(tid).isAnonymous) {
        return false;
    }
    for (TypeId iid : m_types.get(tid).implementedInterfaces) {
        if (symDeclMangleOf(iid) == declMangle) {
            const SymTypeId iSym = m_symTypes.fromTypeId(m_types, iid);
            if (m_symTypes.get(iSym).kind == SymTypeKind::Generic) {
                outArgs = m_symTypes.get(iSym).args;
                return true;
            }
        }
    }
    return false;
}

SymTypeSubst TypeChecker::makeOwnerSubst(SymTypeId memberSym, SymTypeId recvSym, TypeId declaringOwnerCanon) {
    SymTypeSubst subst;
    if (!m_types.isValid(declaringOwnerCanon) || !m_symTypes.dependsOnTypeParam(memberSym)) {
        return subst;
    }
    std::vector<SymDeclId> pending;
    m_symTypes.collectParamDecls(memberSym, pending);
    // 继承来的默认成员以其声明接口的形参书写，因此父接口与所属类型一样必须由接收者给出实参
    auto bindFrom = [&](TypeId tid) {
        const SymDeclId decl = symDeclOfType(tid);
        auto it = std::find(pending.begin(), pending.end(), decl);
        if (decl == INVALID_SYM_DECL_ID || it == pending.end()) {
            return;
        }
        pending.erase(it);
        std::vector<SymTypeId> args;
        extractSymArgsByDecl(recvSym, symDeclMangleOf(m_types.canonicalOf(tid)), args);
        subst.bind(decl, std::move(args));
    };
    const TypeId canon = m_types.canonicalOf(declaringOwnerCanon);
    bindFrom(canon);
    if (!pending.empty()) {
        const auto iit = m_interfaces.find(canon);
        const std::vector<TypeId> supers = iit != m_interfaces.end() ? iit->second.allSupers : m_types.get(canon).implementedInterfaces;
        for (TypeId sup : supers) {
            bindFrom(sup);
        }
    }
    return subst;
}

SymTypeId TypeChecker::confineSymType(SymTypeId sym) {
    return m_symTypes.isValid(sym) && m_symTypes.isClosedOver(sym, currentSymDeclScope()) ? sym : m_symTypes.unknown();
}

SymTypeId TypeChecker::substituteOwnerSymType(SymTypeId memberSym, SymTypeId ownerSym, TypeId declaringOwnerCanon) {
    if (m_symTypes.containsUnknown(memberSym)) {
        return m_symTypes.unknown();
    }
    if (m_symTypes.containsInstDependent(memberSym)) {
        return m_symTypes.instDependent();
    }
    if (!m_symTypes.dependsOnTypeParam(memberSym)) {
        return memberSym;
    }
    const SymTypeId res = confineSymType(m_symTypes.substitute(memberSym, makeOwnerSubst(memberSym, ownerSym, declaringOwnerCanon)));
    return m_symTypes.containsUnknown(res) && m_symTypes.isInstDependent(m_symTypes.unwrapNullable(ownerSym)) ? m_symTypes.instDependent() : res;
}

void TypeChecker::recordInlineOrigin(HirExpr& call, SymTypeId recvSym, const std::vector<SymTypeId>& typeArgs) {
    if (call.symbolId >= m_funcSigs.size() || !m_funcSigs[call.symbolId].isInline) {
        return;
    }
    using ArgKey = HirInlineOrigin::ArgKey;
    auto origin = std::make_shared<HirInlineOrigin>();
    const TypeId owner = m_types.canonicalOf(m_funcSigs[call.symbolId].ownerStructType);
    if (m_symTypeActive) {
        auto keyOf = [&](SymTypeId sym) {
            const SymTypeId own = confineSymType(sym);
            const SymTypeId nullable = m_symTypes.internNullable(own);
            return ArgKey{formatSymType(own, true), formatSymType(m_symTypes.nonNull(own), true), formatSymType(m_symTypes.nullChecked(own), true), formatSymType(nullable, true), formatSymType(m_symTypes.nullChecked(nullable), true)};
        };
        std::vector<SymTypeId> ownerArgs;
        if (m_types.isValid(owner)) {
            extractSymArgsByDecl(recvSym, symDeclMangleOf(owner), ownerArgs);
        }
        std::ranges::transform(ownerArgs, std::back_inserter(origin->ownerArgs), keyOf);
        std::ranges::transform(typeArgs, std::back_inserter(origin->funcArgs), keyOf);
    } else {
        // 非泛型调用方的实参都是具体类型
        auto keyOf = [&](TypeId type) {
            const std::string raw = m_types.logicalTypeKey(type, true);
            const std::string core = m_types.logicalTypeKey(m_types.unwrapNullable(type), true);
            const bool isOpaque = isNullCheckOpaque(type);
            return ArgKey{raw, core, isOpaque ? raw : core, core + "?", isOpaque ? core + "?" : core};
        };
        const TypeId recvType = call.object ? m_types.unwrapNullable(call.object->type) : INVALID_TYPE_ID;
        if (m_types.isValid(owner) && m_types.isValid(recvType) && m_types.canonicalOf(recvType) == owner) {
            std::ranges::transform(m_types.get(recvType).genericDisplayArgs, std::back_inserter(origin->ownerArgs), keyOf);
        }
        if (call.genericCall) {
            std::ranges::transform(call.genericCall->arguments, std::back_inserter(origin->funcArgs), keyOf);
        }
    }
    call.inlineOrigin = std::move(origin);
}

SymTypeId TypeChecker::resolveCallReturnSymType(const SymCallSite& site, HirExpr& call, SymTypeId rawReturnSym, bool hasMultipleCands) {
    if (!m_symTypeActive) {
        recordInlineOrigin(call, INVALID_SYM_TYPE_ID, {});
        return INVALID_SYM_TYPE_ID;
    }
    const auto argSyms = collectArgSyms(site, call.callArgs);
    auto isOpen = [&](SymTypeId sym) { return m_symTypes.dependsOnTypeParam(sym) || m_symTypes.containsUnproven(sym); };
    const bool anyOpen = (m_symTypes.isValid(site.recvSym) && isOpen(site.recvSym)) || std::any_of(argSyms.begin(), argSyms.end(), [&](const auto& a) { return isOpen(a.second); });
    // 相等性依赖必须覆盖未共享的实例，同一个形参也可能从已特化的方法转发给共享体
    std::vector<SymTypeId> typeArgs;
    if (site.typeParams && !site.typeParams->empty()) {
        typeArgs = inferSymTypeArgs(site, argSyms, false);
        call.bodySubst = std::make_shared<SymTypeSubst>(symDeclOf(site.decl), typeArgs);
    }
    if (hasMultipleCands && anyOpen) {
        recordInlineOrigin(call, INVALID_SYM_TYPE_ID, {});
        return m_symTypes.instDependent();
    }
    recordInlineOrigin(call, site.recvSym, typeArgs);
    if (m_symTypes.containsInstDependent(rawReturnSym)) {
        return m_symTypes.instDependent();
    }
    if (m_symTypes.containsUnknown(rawReturnSym)) {
        return m_symTypes.unknown();
    }
    if (!m_symTypes.dependsOnTypeParam(rawReturnSym)) {
        return rawReturnSym;
    }
    // 被调侧的所属类型形参由接收者替换，函数形参由显式或推断出的逻辑类型实参替换，两者缺一即未知
    return confineSymType(m_symTypes.substitute(rawReturnSym, makeCallSubst(site, rawReturnSym, std::move(typeArgs))));
}

SymTypeId TypeChecker::resolveCtorSymType(const SymCallSite& site, const std::vector<HirCallArgInit>& callArgs, const std::string& declMangle) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    const SymTypeId sym = m_symTypes.internGeneric(declMangle, inferSymTypeArgs(site, collectArgSyms(site, callArgs), false));
    return m_symTypes.isValid(sym) ? confineSymType(sym) : m_symTypes.unknown();
}

SymTypeId TypeChecker::memberSymType(SymTypeId memberSym, SymTypeId recvSym, TypeId declOwner, TypeId resultType) {
    if (!m_symTypes.isValid(memberSym)) {
        // 声明不在任何形参环境中时，其具体类型就是声明类型；否则缺少登记即来源不明
        const bool openDecl = m_types.isValid(declOwner) && (m_types.get(declOwner).isLocal || m_types.get(declOwner).isAnonymous || symDeclOfType(declOwner) != INVALID_SYM_DECL_ID);
        return openDecl ? m_symTypes.unknown() : concreteSym(resultType);
    }
    if (m_symTypes.containsInstDependent(memberSym) && !m_symTypes.dependsOnTypeParam(recvSym) && !m_symTypes.containsUnproven(recvSym)) {
        return concreteSym(resultType);
    }
    return substituteOwnerSymType(memberSym, recvSym, declOwner);
}

SymTypeId TypeChecker::slotResultSymType(uint64_t ifaceHash, uint32_t slotIdx, SymTypeId recvSym, TypeId resultType) {
    const TypeId iface = interfaceByHash(ifaceHash);
    if (!m_types.isValid(iface)) {
        return m_symTypes.unknown();
    }
    const auto& syms = m_interfaces.at(iface).slotRetSymTypes;
    return memberSymType(slotIdx < syms.size() ? syms[slotIdx] : INVALID_SYM_TYPE_ID, recvSym, iface, resultType);
}

TypeId TypeChecker::interfaceByHash(uint64_t ifaceHash) {
    for (; m_ifaceByHashCount < m_ifaceOrder.size(); ++m_ifaceByHashCount) {
        const TypeId iface = m_ifaceOrder[m_ifaceByHashCount];
        m_ifaceByHash.emplace(m_types.get(iface).typeHash, iface);
    }
    auto it = m_ifaceByHash.find(ifaceHash);
    return it != m_ifaceByHash.end() ? it->second : INVALID_TYPE_ID;
}

SymTypeId TypeChecker::calleeResultSymType(const HirExpr& call) {
    if (call.symbolId >= m_funcSigs.size()) {
        return m_symTypes.unknown();
    }
    const FuncSig& sig = m_funcSigs[call.symbolId];
    const HirExpr* recv = call.object ? call.object.get() : ((sig.isMemberExtension && !call.callArgs.empty()) ? call.callArgs[0].value.get() : nullptr);
    return funcResultSymType(call.symbolId, recv != nullptr ? symTypeOf(*recv) : INVALID_SYM_TYPE_ID, call.type);
}

SymTypeId TypeChecker::funcResultSymType(uint32_t funcId, SymTypeId recvSym, TypeId resultType) {
    if (funcId >= m_funcSigs.size()) {
        return m_symTypes.unknown();
    }
    const FuncSig& sig = m_funcSigs[funcId];
    if (sig.astDecl != nullptr && !sig.astDecl->typeParams.empty()) {
        // 泛型函数的类型实参只存在于调用点，此处没有证据
        return m_symTypes.dependsOnTypeParam(sig.returnSymType) || !m_symTypes.isValid(sig.returnSymType) ? m_symTypes.unknown() : sig.returnSymType;
    }
    if (sig.isCtor && symDeclMangleOf(sig.ownerStructType).empty()) {
        return concreteSym(sig.ownerStructType);
    }
    return memberSymType(sig.returnSymType, recvSym, sig.ownerStructType, resultType);
}

SymTypeId TypeChecker::operatorResultSymType(const OperatorMatch& op, SymTypeId recvSym) {
    return op.isVirtual ? slotResultSymType(op.ifaceHash, op.slotIdx, recvSym, op.returnType) : funcResultSymType(op.funcId, recvSym, op.returnType);
}

SymTypeId TypeChecker::operatorParamSymType(const OperatorMatch& op, SymTypeId recvSym, size_t userIndex) {
    const size_t concreteIndex = op.isVirtual ? userIndex : userIndex + 1u;
    const TypeId type = concreteIndex < op.paramTypes.size() ? op.paramTypes[concreteIndex] : INVALID_TYPE_ID;
    if (op.isVirtual) {
        const TypeId iface = interfaceByHash(op.ifaceHash);
        if (!m_types.isValid(iface)) {
            return m_symTypes.unknown();
        }
        const auto& slots = m_interfaces.at(iface).slotParamSymTypes;
        const bool known = op.slotIdx < slots.size() && userIndex < slots[op.slotIdx].size();
        return memberSymType(known ? slots[op.slotIdx][userIndex] : INVALID_SYM_TYPE_ID, recvSym, iface, type);
    }
    if (op.funcId >= m_funcSigs.size()) {
        return m_symTypes.unknown();
    }
    const FuncSig& sig = m_funcSigs[op.funcId];
    return memberSymType(concreteIndex < sig.paramSymTypes.size() ? sig.paramSymTypes[concreteIndex] : INVALID_SYM_TYPE_ID, recvSym, sig.ownerStructType, type);
}

SymTypeId TypeChecker::propSymType(const PropMeta& prop, TypeId owner, SymTypeId ownerSym, TypeId resultType) {
    return memberSymType(prop.symType, ownerSym, owner, resultType);
}

SymTypeId TypeChecker::variantFieldSymType(TypeId enumType, uint32_t ordinal, size_t field, SymTypeId enumSym, TypeId resultType) {
    const auto& syms = m_structs[enumType].enumVariantFieldSymTypes;
    const bool known = ordinal < syms.size() && field < syms[ordinal].size();
    return memberSymType(known ? syms[ordinal][field] : INVALID_SYM_TYPE_ID, enumSym, enumType, resultType);
}

CallArgSyms TypeChecker::variantArgSymsOf(TypeId enumType, uint32_t ordinal, SymTypeId enumSym, const std::vector<TypeId>& fieldTypes) {
    CallArgSyms out;
    if (m_symTypeActive) {
        for (size_t i = 0; i < fieldTypes.size(); ++i) {
            out.params.push_back(variantFieldSymType(enumType, ordinal, i, enumSym, fieldTypes[i]));
        }
    }
    return out;
}

SymTypeId TypeChecker::funcRefSymType(uint32_t funcId, SymTypeId recvSym, size_t firstParam, const std::vector<TypeId>& userParams, TypeId retType) {
    if (!m_symTypeActive || funcId >= m_funcSigs.size()) {
        return INVALID_SYM_TYPE_ID;
    }
    const FuncSig& sig = m_funcSigs[funcId];
    std::vector<SymTypeId> params;
    for (size_t i = 0; i < userParams.size(); ++i) {
        const size_t full = firstParam + i;
        params.push_back(memberSymType(full < sig.paramSymTypes.size() ? sig.paramSymTypes[full] : INVALID_SYM_TYPE_ID, recvSym, sig.ownerStructType, userParams[i]));
    }
    return m_symTypes.internFunction(false, params, funcResultSymType(funcId, recvSym, retType), sig.isSuspend);
}

SymTypeId TypeChecker::slotRefSymType(const InterfaceMethodSig& slot, SymTypeId recvSym, bool openRecv) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    std::vector<SymTypeId> params = slotArgSymsOf(slot, recvSym).params;
    if (!openRecv) {
        params.erase(params.begin());
    }
    return m_symTypes.internFunction(false, params, slotResultSymType(m_types.get(slot.declaringInterface).typeHash, slot.slotIdx, recvSym, slot.returnType), slot.isSuspend);
}

SymTypeId TypeChecker::namedTypeSym(TypeId type) {
    return m_symTypeActive && symDeclMangleOf(type).empty() ? concreteSym(type) : INVALID_SYM_TYPE_ID;
}

SymTypeId TypeChecker::extPropSymType(const ExtPropMatch& match, SymTypeId recvSym) {
    // 成员扩展属性的类型以分派接收者所属声明的形参书写，与扩展接收者无关
    const SymTypeId ownerSym = match.isMemberExt ? m_state.enclosingThisStack[match.dispatchThisIdx].symType : recvSym;
    return m_symTypeActive ? funcResultSymType(match.prop->getterFuncId, ownerSym, match.prop->propType) : INVALID_SYM_TYPE_ID;
}

SymTypeId TypeChecker::enclosingTypeSym(TypeId type) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    const auto it = m_structs.find(type);
    const bool isOpen = it != m_structs.end() && it->second.astDecl != nullptr && !it->second.astDecl->typeParams.empty();
    return isOpen ? confineSymType(makeOwnerSelfSymType(type, *it->second.astDecl)) : concreteSym(type);
}

SymTypeId TypeChecker::safeReceiverSymType(const HirExpr& recv, bool isResult) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    const SymTypeId recvSym = m_symTypes.nonNull(symTypeOf(recv));
    if (!isResult) {
        return recvSym;
    }
    const SymTypeNode& node = m_symTypes.get(recvSym);
    return node.kind == SymTypeKind::Generic && node.args.size() == 2u ? node.args[0] : m_symTypes.unknown();
}

SymTypeId TypeChecker::resultErrSymType(const HirExpr& result) {
    const SymTypeNode& node = m_symTypes.get(m_symTypes.unwrapNullable(symTypeOf(result)));
    return node.kind == SymTypeKind::Generic && node.args.size() == 2u ? node.args[1] : m_symTypes.unknown();
}

void TypeChecker::attachFuncRefSym(HirExpr& closure, SymTypeId signatureSym, TypeId expectedType) {
    if (!m_symTypeActive || closure.closureFunc == nullptr) {
        return;
    }
    const size_t paramCount = closure.closureFunc->params.size() - 1u;
    auto usable = [&](SymTypeId sym) {
        const SymTypeNode& node = m_symTypes.get(sym);
        return node.kind == SymTypeKind::Function && node.args.size() == paramCount && !m_symTypes.containsUnproven(sym);
    };
    SymTypeId fnSym = signatureSym;
    if (!usable(fnSym)) {
        fnSym = m_types.isValid(unwrapFunExpected(expectedType)) ? m_symTypes.unwrapNullable(expectedSymOf(expectedType)) : INVALID_SYM_TYPE_ID;
    }
    if (!usable(fnSym)) {
        fnSym = independentConcreteSym(closure.type);
    }
    const SymTypeNode node = m_symTypes.get(fnSym);
    const bool isFn = node.kind == SymTypeKind::Function;
    closure.symType = fnSym;
    fillClosureLogicalKeysFromSym(*closure.closureFunc, isFn ? node.args : std::vector<SymTypeId>(paramCount, m_symTypes.unknown()), isFn ? node.ret : m_symTypes.unknown(), fnSym);
}

SymTypeId TypeChecker::elemSymType(SymTypeId containerSym) const {
    const SymTypeNode& node = m_symTypes.get(m_symTypes.unwrapNullable(containerSym));
    switch (node.kind) {
    case SymTypeKind::InlineArray:
    case SymTypeKind::Range:
    case SymTypeKind::RawArray:
    case SymTypeKind::BuiltinArray:
        return node.elem;
    case SymTypeKind::InstDependent:
        return m_symTypes.instDependent();
    default:
        return m_symTypes.unknown();
    }
}

SymTypeId TypeChecker::bindDestructureComponent(TypeId srcType, SymTypeId srcSym, size_t index, const SourceLoc& loc, HirDestructureBinding& out) {
    const std::string compName = "component" + std::to_string(index + 1u);
    const auto& meta = m_structs[srcType];
    uint32_t matched = INVALID_LIR_ID;
    if (auto mit = meta.methodOverloads.find(compName); mit != meta.methodOverloads.end()) {
        for (uint32_t mid : mit->second) {
            if (m_funcSigs[mid].paramTypes.size() == 1u) {
                matched = mid;
                break;
            }
        }
    }
    if (matched == INVALID_LIR_ID) {
        diagError(m_currentFile, loc, "type '" + m_types.nameOf(srcType) + "' has no '" + compName + "()' for destructuring");
        return INVALID_SYM_TYPE_ID;
    }
    if (!m_funcChecked[matched] && m_funcSigs[matched].astDecl != nullptr) {
        checkFunction(matched, *m_hirMod);
    }
    if (m_funcSigs[matched].isSuspend)
        diagError(m_currentFile, loc, "cannot use suspend function '" + compName + "' for destructuring");
    out.componentFuncId = matched;
    out.varType = m_funcSigs[matched].returnType;
    if (auto lrit = meta.logicalMethodRetTypes.find(matched); lrit != meta.logicalMethodRetTypes.end() && m_types.isValid(lrit->second)) {
        out.varType = lrit->second;
    }
    return m_symTypeActive ? funcResultSymType(matched, srcSym, out.varType) : INVALID_SYM_TYPE_ID;
}

SymTypeId TypeChecker::forElemSymType(const HirStmt& loop, SymTypeId iterableSym, TypeId elemType) {
    if (loop.forIsIndexedList) {
        return funcResultSymType(loop.forListGetFn, iterableSym, elemType);
    }
    if (loop.forIsIndexedSlice) {
        std::vector<SymTypeId> args;
        extractSymArgsByDecl(iterableSym, symDeclMangleOf(loop.iterable->type), args);
        return args.size() == 1u ? args[0] : m_symTypes.unknown();
    }
    if (loop.forIsIterator) {
        const SymTypeId iterSym = loop.forIteratorVirtual ? slotResultSymType(loop.forIteratorIfaceHash, loop.forIteratorSlotIdx, iterableSym, loop.forIterObjType) : funcResultSymType(loop.forIteratorFn, iterableSym, loop.forIterObjType);
        return loop.forNextVirtual ? slotResultSymType(loop.forNextIfaceHash, loop.forNextSlotIdx, iterSym, elemType) : funcResultSymType(loop.forNextFn, iterSym, elemType);
    }
    return loop.iterable->type == m_types.stringType() ? concreteSym(elemType) : elemSymType(iterableSym);
}

bool TypeChecker::isNullCheckOpaque(TypeId type) const {
    const TypeKind kind = m_types.get(m_types.unwrapNullable(type)).kind;
    return kind == TypeKind::AnyRef || kind == TypeKind::Interface || kind == TypeKind::Function;
}

bool TypeChecker::mayBeNullable(TypeId type, SymTypeId sym) {
    return m_types.isNullable(type) || (m_symTypeActive && m_symTypes.isValid(sym) && m_symTypes.nonNull(sym) != sym);
}

bool TypeChecker::dependsOnInstance(SymTypeId sym) const {
    return m_symTypes.dependsOnTypeParam(sym) || m_symTypes.containsUnproven(sym);
}

bool TypeChecker::symParamImplements(SymTypeId param, TypeId iface) const {
    for (const auto& sc : m_symTypeParamStack) {
        for (const auto& [name, sym] : sc.bindings) {
            if (sym == param) {
                const auto bit = sc.declBounds.find(name);
                return bit != sc.declBounds.end() && m_types.isSubtype(bit->second, iface);
            }
        }
    }
    return false;
}

// 类型检查按各实例的实参决定收窄是否生效，契约只能采信对所有实例都成立的结论。类皆为 final，因此只有 AnyRef 与接口能够真正收窄
TypeChecker::SymNarrowing TypeChecker::classifyNarrowing(SymTypeId src, TypeId srcType, SymTypeId target, TypeId targetType) {
    if (m_symTypes.containsUnproven(src) || m_symTypes.containsUnproven(target)) {
        return SymNarrowing::PerInstance;
    }
    const SymTypeId s = m_symTypes.unwrapNullable(src);
    const SymTypeId t = m_symTypes.unwrapNullable(target);
    const SymTypeNode sn = m_symTypes.get(s);
    const SymTypeKind tk = m_symTypes.get(t).kind;
    if (s == t) {
        return SymNarrowing::Always;
    }
    if (sn.kind == SymTypeKind::TypeParam || sn.kind == SymTypeKind::NonNull || sn.kind == SymTypeKind::NullChecked) {
        return SymNarrowing::PerInstance;
    }
    const TypeId st = m_types.unwrapNullable(srcType);
    const TypeId tt = m_types.unwrapNullable(targetType);
    if (st == m_types.anyRefType()) {
        return sn.kind == SymTypeKind::Concrete ? SymNarrowing::Always : SymNarrowing::PerInstance;
    }
    if (m_types.get(st).kind != TypeKind::Interface) {
        return SymNarrowing::Never;
    }
    const bool isStable = !m_symTypes.dependsOnTypeParam(s);
    if (tk == SymTypeKind::TypeParam || tk == SymTypeKind::NonNull || tk == SymTypeKind::NullChecked) {
        return isStable && symParamImplements(m_symTypes.unwrapNonNull(t), st) ? SymNarrowing::Always : SymNarrowing::PerInstance;
    }
    if (!m_types.isNullable(srcType) && m_types.get(tt).kind == TypeKind::Interface) {
        return SymNarrowing::Always;
    }
    if (sn.kind != SymTypeKind::Generic || (isStable && !m_symTypes.dependsOnTypeParam(t))) {
        return m_types.isSubtype(tt, st) ? SymNarrowing::Always : SymNarrowing::Never;
    }
    std::vector<SymTypeId> args;
    return extractSymArgsByDecl(t, sn.declMangle, args) && args == sn.args ? SymNarrowing::Always : SymNarrowing::PerInstance;
}

SymTypeId TypeChecker::instanceNarrowed() {
    m_state.hasInstanceNarrowing = true;
    return m_symTypes.unknown();
}

SymTypeId TypeChecker::narrowedSymType(SymTypeId src, TypeId srcType, SymTypeId target, TypeId targetType) {
    if (m_symTypes.isSameCore(src, target)) {
        return m_symTypes.narrower(src, target);
    }
    // 对非空值检查可空目标不改变类型；目标是否可空随实例变化时不能下结论
    if (m_symTypes.nonNull(src) == src && m_symTypes.nonNull(target) != target) {
        return m_symTypes.isNullable(target) ? src : instanceNarrowed();
    }
    switch (classifyNarrowing(src, srcType, target, targetType)) {
    case SymNarrowing::Always:
        return target;
    case SymNarrowing::Never:
        // 只有实参恰好相等的实例才会同时去空，此时可空性不能一概而论
        return m_symTypes.isNullable(src) && (dependsOnInstance(src) || dependsOnInstance(target)) ? instanceNarrowed() : src;
    default:
        return instanceNarrowed();
    }
}

SymTypeId TypeChecker::stackedFactSym(const SmartCastFact& prior, const SmartCastFact& next, bool isReplaced) {
    const SymTypeId p = prior.narrowedSym;
    const SymTypeId n = m_symTypes.isValid(next.narrowedSym) ? next.narrowedSym : m_symTypes.unknown();
    if (m_symTypes.isSameCore(p, n)) {
        return m_symTypes.narrower(p, n);
    }
    if (m_symTypes.containsUnproven(p) || m_symTypes.containsUnproven(n)) {
        return instanceNarrowed();
    }
    if (!m_symTypes.dependsOnTypeParam(p) && !m_symTypes.dependsOnTypeParam(n)) {
        return isReplaced ? n : p;
    }
    // 前一结论只有严格窄于后一结论时才会保留；后者为 final 类型或前者为 AnyRef 时不可能发生
    const SymTypeKind nk = m_symTypes.get(n).kind;
    const bool isFinal = (nk == SymTypeKind::Concrete || nk == SymTypeKind::Generic) && m_types.isValid(next.narrowedType) && next.narrowedType != m_types.anyRefType() && m_types.get(next.narrowedType).kind != TypeKind::Interface;
    const bool isAnyRef = m_symTypes.get(m_symTypes.unwrapNullable(p)).concreteType == m_types.anyRefType();
    // 前者为非空 AnyRef 而后者可空时，只有后者恰为 AnyRef? 的实例保留前者
    return isFinal || (isAnyRef && (m_symTypes.isNullable(p) || m_symTypes.nonNull(n) == n)) ? n : instanceNarrowed();
}

SymTypeId TypeChecker::assignedSymType(SymTypeId target, SymTypeId value) {
    if (m_symTypes.isSameCore(target, value)) {
        return m_symTypes.narrower(target, value);
    }
    // 赋值只在变量可空而右值非空时收窄
    if (m_symTypes.nonNull(target) == target || m_symTypes.isNullable(value)) {
        return target;
    }
    return m_symTypes.isNullable(target) && m_symTypes.nonNull(value) == value ? value : instanceNarrowed();
}

SymTypeId TypeChecker::checkTargetSymType(const AstTypeName& target, TypeId targetType, bool isVariant) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    const SymTypeId sym = isVariant ? independentConcreteSym(targetType) : resolveSymTypeName(target, m_currentFile);
    return m_symTypes.isValid(sym) ? sym : m_symTypes.unknown();
}

SymTypeId TypeChecker::bindingSymType(const AstTypeName* annot, SymTypeId valueSym) {
    if (!m_symTypeActive) {
        return INVALID_SYM_TYPE_ID;
    }
    const SymTypeId sym = annot != nullptr ? resolveSymTypeName(*annot, m_currentFile) : valueSym;
    return m_symTypes.isValid(sym) ? sym : m_symTypes.unknown();
}

SymTypeId TypeChecker::symTypeOf(const HirExpr& expr) {
    if (m_symTypes.isValid(expr.symType)) {
        return expr.symType;
    }
    return m_symTypeActive ? deriveFallbackSymType(expr) : concreteSym(expr.type);
}

SymTypeId TypeChecker::deriveFallbackSymType(const HirExpr& expr) {
    auto symOf = [&](const std::unique_ptr<HirExpr>& child) { return child ? symTypeOf(*child) : m_symTypes.unknown(); };
    // 节点未登记符号类型时按其语义推导：语言固定类型直接给出，调用取自真实被调声明，其余一律 Unknown，不以占位相等放行
    switch (expr.kind) {
    case HirExpr::Kind::IntLit:
    case HirExpr::Kind::FloatLit:
    case HirExpr::Kind::BoolLit:
    case HirExpr::Kind::CharLit:
    case HirExpr::Kind::StringLit:
    case HirExpr::Kind::StringTemplate:
    case HirExpr::Kind::UnitLit:
    case HirExpr::Kind::TypeCheck:
    case HirExpr::Kind::RefEq:
    case HirExpr::Kind::RefNeq:
    case HirExpr::Kind::AnyEquals:
    case HirExpr::Kind::Equals:
    case HirExpr::Kind::AnyHashCode:
    case HirExpr::Kind::HashCode:
    case HirExpr::Kind::AnyToString:
    case HirExpr::Kind::ToString:
    case HirExpr::Kind::StringLen:
    case HirExpr::Kind::StringTrimIndent:
    case HirExpr::Kind::CharCode:
    case HirExpr::Kind::CharFromInt:
    case HirExpr::Kind::FloatToBits:
    case HirExpr::Kind::FloatFromBits:
    case HirExpr::Kind::NumCast:
    case HirExpr::Kind::EnumName:
    case HirExpr::Kind::EnumOrdinal:
    case HirExpr::Kind::RawArrayLen:
    case HirExpr::Kind::Break:
    case HirExpr::Kind::Continue:
    case HirExpr::Kind::Return:
    case HirExpr::Kind::Panic:
    case HirExpr::Kind::ZeroInit:
    case HirExpr::Kind::TypeWitnessConst:
    case HirExpr::Kind::TypeWitnessDeriveNullable:
        return concreteSym(expr.type);
    case HirExpr::Kind::NullLit:
        // 字面量 null 的类型已按目标提升，但它本身不能证明目标的来源
        return concreteSym(m_types.nullableNothingType());
    case HirExpr::Kind::GetSingleton:
    case HirExpr::Kind::GlobalRef:
        // 单例与顶层变量不在任何形参环境中，具体类型就是声明类型
        return concreteSym(expr.type);
    case HirExpr::Kind::StructConstruct:
    case HirExpr::Kind::ClassAlloc:
    case HirExpr::Kind::EnumConstruct:
        return m_types.isValid(expr.type) && symDeclMangleOf(expr.type).empty() ? concreteSym(expr.type) : independentConcreteSym(expr.type);
    case HirExpr::Kind::ClosureCreate:
    case HirExpr::Kind::RawArrayAlloc:
    case HirExpr::Kind::ArrayInitLambda:
    case HirExpr::Kind::ArrayInitList:
        return independentConcreteSym(expr.type);
    case HirExpr::Kind::Call:
    case HirExpr::Kind::MethodCall:
        return calleeResultSymType(expr);
    case HirExpr::Kind::PropGetCall:
        return expr.isVirtualProp ? slotResultSymType(expr.vcallIfaceHash, expr.vcallSlotIdx, symOf(expr.object), expr.type) : calleeResultSymType(expr);
    case HirExpr::Kind::VirtualCall:
        return slotResultSymType(expr.vcallIfaceHash, expr.vcallSlotIdx, symOf(expr.object), expr.type);
    case HirExpr::Kind::ClosureCall: {
        const SymTypeId fs = m_symTypes.unwrapNullable(symOf(expr.object));
        if (m_symTypes.get(fs).kind == SymTypeKind::Function) {
            return m_symTypes.get(fs).ret;
        }
        return m_symTypes.isInstDependent(fs) ? fs : m_symTypes.unknown();
    }
    case HirExpr::Kind::Unary:
        return expr.unaryOp == UnaryOp::Not ? concreteSym(expr.type) : symOf(expr.operand);
    case HirExpr::Kind::IntInv:
        return symOf(expr.operand);
    case HirExpr::Kind::Binary:
        switch (expr.binaryOp) {
        case HirBinaryOp::Mul:
        case HirBinaryOp::Div:
        case HirBinaryOp::Rem:
        case HirBinaryOp::Add:
        case HirBinaryOp::Sub:
        case HirBinaryOp::BitAnd:
        case HirBinaryOp::BitOr:
        case HirBinaryOp::BitXor:
        case HirBinaryOp::Shl:
        case HirBinaryOp::Shr:
        case HirBinaryOp::Ushr:
        case HirBinaryOp::RangeStep:
            return symOf(expr.lhs);
        case HirBinaryOp::RangeTo:
        case HirBinaryOp::RangeUntil:
        case HirBinaryOp::RangeDownTo:
            return m_symTypes.internRange(symOf(expr.lhs));
        default:
            return concreteSym(expr.type);
        }
    case HirExpr::Kind::NullableWrap:
        return m_symTypes.internNullable(symOf(expr.operand ? expr.operand : expr.object));
    case HirExpr::Kind::NullableUnwrap:
    case HirExpr::Kind::NullAssert:
        return m_symTypes.nonNull(symOf(expr.operand ? expr.operand : expr.object));
    case HirExpr::Kind::UncheckedRefCast:
    case HirExpr::Kind::SmartCastRef:
    case HirExpr::Kind::LateinitCheck:
    case HirExpr::Kind::ObjGuard:
        return symOf(expr.operand ? expr.operand : expr.object);
    case HirExpr::Kind::Block:
        if (expr.tailExpr) {
            return symOf(expr.tailExpr);
        }
        return expr.type == m_types.unitType() || expr.type == m_types.nothingType() ? concreteSym(expr.type) : m_symTypes.unknown();
    default:
        return m_symTypes.unknown();
    }
}

TypeId TypeChecker::symTypeToTypeId(SymTypeId sid, SymDeclId ownerDecl, const std::vector<TypeId>& ownerRawArgs, const SourceLoc& loc, const std::string& file) {
    if (!m_symTypes.isValid(sid)) {
        return INVALID_TYPE_ID;
    }
    const SymTypeNode node = m_symTypes.get(sid);
    switch (node.kind) {
    case SymTypeKind::Concrete:
        return node.concreteType;
    case SymTypeKind::TypeParam:
        // 只认所属声明自身的形参，其他声明的同编号形参不得按位置取用实参
        return node.paramDecl == ownerDecl && node.paramIndex < ownerRawArgs.size() ? ownerRawArgs[node.paramIndex] : INVALID_TYPE_ID;
    case SymTypeKind::Nullable: {
        TypeId e = symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file);
        if (!m_types.isValid(e)) {
            return INVALID_TYPE_ID;
        }
        if (e == m_types.nothingType()) {
            return m_types.nullableNothingType();
        }
        return m_types.isNullable(e) ? e : m_types.internNullable(e);
    }
    case SymTypeKind::NonNull:
        return m_types.unwrapNullable(symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file));
    case SymTypeKind::NullChecked: {
        const TypeId e = symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file);
        return isNullCheckOpaque(e) ? e : m_types.unwrapNullable(e);
    }
    case SymTypeKind::InlineArray: {
        TypeId e = symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file);
        return m_types.isValid(e) ? m_types.internArray(e, node.arrayLen) : INVALID_TYPE_ID;
    }
    case SymTypeKind::Range: {
        TypeId e = symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file);
        return m_types.isValid(e) ? m_types.internRange(e) : INVALID_TYPE_ID;
    }
    case SymTypeKind::RawArray: {
        TypeId e = symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file);
        return m_types.isValid(e) ? m_types.internRawArray(e) : INVALID_TYPE_ID;
    }
    case SymTypeKind::BuiltinArray: {
        TypeId e = symTypeToTypeId(node.elem, ownerDecl, ownerRawArgs, loc, file);
        if (!m_types.isValid(e)) {
            return INVALID_TYPE_ID;
        }
        return instantiateGenericType("std.Array", {e}, loc, file);
    }
    case SymTypeKind::Function: {
        std::vector<TypeId> ps;
        ps.reserve(node.args.size());
        for (SymTypeId p : node.args) {
            TypeId pt = symTypeToTypeId(p, ownerDecl, ownerRawArgs, loc, file);
            if (!m_types.isValid(pt)) {
                return INVALID_TYPE_ID;
            }
            ps.push_back(pt);
        }
        TypeId rt = symTypeToTypeId(node.ret, ownerDecl, ownerRawArgs, loc, file);
        return m_types.isValid(rt) ? m_types.internFunction(ps, rt, node.isReceiverFunc, node.isSuspendFunc) : INVALID_TYPE_ID;
    }
    case SymTypeKind::Generic: {
        std::vector<TypeId> gs;
        gs.reserve(node.args.size());
        for (SymTypeId a : node.args) {
            TypeId ga = symTypeToTypeId(a, ownerDecl, ownerRawArgs, loc, file);
            if (!m_types.isValid(ga)) {
                return INVALID_TYPE_ID;
            }
            gs.push_back(ga);
        }
        std::string savedFile = m_currentFile;
        m_currentFile = file;
        TypeId res = instantiateGenericType(node.declMangle, gs, loc, file);
        m_currentFile = savedFile;
        return res;
    }
    default:
        return INVALID_TYPE_ID;
    }
}

void TypeChecker::fillFuncLogicalKeysFromSym(HirFunction& hf, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym, bool skipEnv) {
    if (paramSyms.empty() && !m_symTypes.isValid(retSym)) {
        return;
    }
    size_t startIdx = skipEnv ? 1u : 0u;
    size_t expectedCount = hf.params.size() >= startIdx ? (hf.params.size() - startIdx) : 0u;
    if (paramSyms.size() == expectedCount) {
        std::vector<std::string> pks;
        pks.reserve(paramSyms.size());
        bool ok = true;
        for (SymTypeId ps : paramSyms) {
            if (!m_symTypes.isValid(ps)) {
                ok = false;
                break;
            }
            pks.push_back(formatSymType(ps, true));
        }
        if (ok) {
            hf.logicalParamKeys = std::move(pks);
        }
    }
    if (m_symTypes.isValid(retSym)) {
        hf.logicalReturnKey = formatSymType(retSym, true);
    }
}

void TypeChecker::fillClosureLogicalKeysFromSym(HirFunction& hf, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym, SymTypeId closureTypeSym) {
    fillFuncLogicalKeysFromSym(hf, paramSyms, retSym, true);
    if (m_symTypes.isValid(closureTypeSym)) {
        hf.logicalClosureTypeSigKey = formatSymType(closureTypeSym, true);
    }
}

void TypeChecker::fillCaptureIdentityLogicalKeys(HirCaptureIdentity& cid, const CaptureOrigin& origin) {
    if (m_symTypes.isValid(origin.symSemanticType)) {
        cid.logicalSemanticTypeKey = formatSymType(origin.symSemanticType, true);
    }
    if (m_symTypes.isValid(origin.symStorageType)) {
        cid.logicalStorageTypeKey = formatSymType(origin.symStorageType, true);
    }
}

TypeChecker::SymTypeParamScope TypeChecker::makeSymParamScope(const void* decl, const std::vector<AstTypeParam>& typeParams, const std::vector<AstWhereConstraint>& whereConstraints, const std::string& file, bool isOwner,
                                                              const std::vector<bool>* isErased, const std::vector<TypeId>* concreteArgs) {
    SymTypeParamScope sc;
    sc.frame = SymDeclFrame{symDeclOf(decl), isOwner};
    auto isPlainNamed = [](const AstTypeName& t) { return t.typeArgs.empty() && !t.isFuncType && !t.isReceiverFuncType; };
    for (size_t i = 0; i < typeParams.size(); ++i) {
        const auto& tp = typeParams[i];
        std::vector<const AstTypeName*> astBounds;
        if (tp.hasUpperBound) {
            astBounds.push_back(&tp.upperBound);
        }
        for (const auto& wc : whereConstraints) {
            if (wc.paramName == tp.name) {
                astBounds.push_back(&wc.bound);
            }
        }
        // 登记首个非泛型的命名上界；AnyRef 与接口上界都排除可空实参，AnyValue 与无约束则允许
        TypeId boundTid = INVALID_TYPE_ID;
        bool isNonNull = false;
        for (const AstTypeName* btn : astBounds) {
            if (isPlainNamed(*btn) && btn->name == "AnyValue") {
                continue;
            }
            const TypeId named = isPlainNamed(*btn) ? lookupNamedType(btn->name, file) : INVALID_TYPE_ID;
            isNonNull = isNonNull || !btn->typeArgs.empty() || btn->name == "AnyRef" || m_types.isReference(named);
            if (!m_types.isValid(boundTid) && btn->name != "AnyRef") {
                boundTid = named;
            }
        }
        sc.bindings.emplace(tp.name, m_symTypes.internTypeParam(sc.frame.decl, isOwner, static_cast<uint32_t>(i), isNonNull));
        sc.isOwnerParam.emplace(tp.name, isOwner);
        sc.declFiles.emplace(tp.name, file);
        const bool erased = (isErased != nullptr && i < isErased->size()) ? (*isErased)[i] : false;
        sc.isErasedParam.emplace(tp.name, erased);
        if (concreteArgs != nullptr && i < concreteArgs->size() && m_types.isValid((*concreteArgs)[i])) {
            sc.concreteBindings.emplace(tp.name, (*concreteArgs)[i]);
        }
        if (m_types.isValid(boundTid)) {
            sc.declBounds.emplace(tp.name, boundTid);
        }
        if (!astBounds.empty()) {
            sc.declBoundAsts.emplace(tp.name, std::move(astBounds));
        }
    }
    return sc;
}

TypeChecker::SymTypeParamScope TypeChecker::makeTypeSymParamScope(const AstTypeDecl& decl, const std::string& file, bool isOwner, TypeId ownerCanon) {
    if (m_types.isValid(ownerCanon)) {
        const TypeInfo& ti = m_types.get(m_types.canonicalOf(ownerCanon));
        const std::vector<bool>* erasedPtr = (ti.genericArgIsShared.size() == decl.typeParams.size()) ? &ti.genericArgIsShared : nullptr;
        const std::vector<TypeId>* argsPtr = (ti.genericDisplayArgs.size() == decl.typeParams.size()) ? &ti.genericDisplayArgs : nullptr;
        return makeSymParamScope(&decl, decl.typeParams, decl.whereConstraints, file, isOwner, erasedPtr, argsPtr);
    }
    return makeSymParamScope(&decl, decl.typeParams, decl.whereConstraints, file, isOwner);
}

TypeChecker::SymTypeParamScope TypeChecker::makeFuncSymParamScope(const AstFuncDecl& decl, const std::string& file, const HirFunction* hirFn) {
    if (hirFn != nullptr && !decl.typeParams.empty() && hirFn->canonicalArguments.size() == decl.typeParams.size()) {
        std::vector<bool> erased(decl.typeParams.size(), false);
        for (size_t i = 0; i < decl.typeParams.size(); ++i) {
            const TypeId cArg = hirFn->canonicalArguments[i];
            if (!m_types.isValid(cArg) || !m_types.isReference(cArg)) {
                continue;
            }
            if (decl.isInline) {
                // inline 泛型函数自身按调用点展开，引用形参在检查模板体时按擦除形参判定，再由内联器按调用点实参决定是否传播
                erased[i] = true;
            } else {
                erased[i] = (i >= hirFn->runtimeTypeRequired.size() || !hirFn->runtimeTypeRequired[i]);
            }
        }
        return makeSymParamScope(&decl, decl.typeParams, decl.whereConstraints, file, false, &erased, &hirFn->canonicalArguments);
    }
    return makeSymParamScope(&decl, decl.typeParams, decl.whereConstraints, file, false);
}

TypeChecker::SymEnvironment TypeChecker::enterOwnerSymEnvironment(const AstTypeDecl* decl, const std::string& file, TypeId ownerCanon) {
    if (decl == nullptr || decl->typeParams.empty()) {
        return SymEnvironment(*this, m_symTypeParamStack, m_symTypeActive);
    }
    return SymEnvironment(*this, {makeTypeSymParamScope(*decl, file, true, ownerCanon)}, true);
}

bool TypeChecker::hasErasedSymParamInScope() const {
    if (!m_symTypeActive) {
        return false;
    }
    for (const auto& sc : m_symTypeParamStack) {
        for (const auto& [name, erased] : sc.isErasedParam) {
            (void)name;
            if (erased) {
                return true;
            }
        }
    }
    return false;
}

void TypeChecker::markCurrentBodyUnproven() {
    m_state.bodyRelations.emplace_back(m_symTypes.unknown(), m_symTypes.unknown());
}

bool TypeChecker::isSymProvablyNullable(SymTypeId sym) const {
    if (!m_symTypes.isValid(sym)) {
        return false;
    }
    const SymTypeNode& n = m_symTypes.get(sym);
    if (n.kind == SymTypeKind::Nullable) {
        return true;
    }
    if (n.kind == SymTypeKind::Sam) {
        return isSymProvablyNullable(n.elem);
    }
    if (n.kind == SymTypeKind::Concrete) {
        return m_types.isValid(n.concreteType) && m_types.isNullable(n.concreteType);
    }
    if (n.kind == SymTypeKind::TypeParam) {
        for (size_t si = m_symTypeParamStack.size(); si > 0u; --si) {
            const auto& sc = m_symTypeParamStack[si - 1u];
            if (sc.frame.decl != n.paramDecl) {
                continue;
            }
            for (const auto& [pname, psym] : sc.bindings) {
                if (psym == sym) {
                    auto eit = sc.isErasedParam.find(pname);
                    if (eit != sc.isErasedParam.end() && !eit->second) {
                        auto cit = sc.concreteBindings.find(pname);
                        return cit != sc.concreteBindings.end() && m_types.isValid(cit->second) && m_types.isNullable(cit->second);
                    }
                    return false;
                }
            }
        }
    }
    return false;
}

SymTypeId TypeChecker::unfoldNonErasedSymParam(SymTypeId sym) {
    if (!m_symTypes.isValid(sym)) {
        return sym;
    }
    const SymTypeNode n = m_symTypes.get(sym);
    auto lookupConcreteIfNotErased = [&](SymTypeId tpSym) -> TypeId {
        const SymTypeNode& tn = m_symTypes.get(tpSym);
        if (tn.kind != SymTypeKind::TypeParam) {
            return INVALID_TYPE_ID;
        }
        for (size_t si = m_symTypeParamStack.size(); si > 0u; --si) {
            const auto& sc = m_symTypeParamStack[si - 1u];
            if (sc.frame.decl != tn.paramDecl) {
                continue;
            }
            for (const auto& [pname, psym] : sc.bindings) {
                if (psym == tpSym) {
                    auto eit = sc.isErasedParam.find(pname);
                    if (eit != sc.isErasedParam.end() && !eit->second) {
                        auto cit = sc.concreteBindings.find(pname);
                        if (cit != sc.concreteBindings.end() && m_types.isValid(cit->second)) {
                            return cit->second;
                        }
                    }
                    return INVALID_TYPE_ID;
                }
            }
        }
        return INVALID_TYPE_ID;
    };
    if (n.kind == SymTypeKind::TypeParam) {
        const TypeId c = lookupConcreteIfNotErased(sym);
        return m_types.isValid(c) ? concreteSym(c) : sym;
    }
    if (n.kind == SymTypeKind::NonNull) {
        const TypeId c = lookupConcreteIfNotErased(n.elem);
        return m_types.isValid(c) ? concreteSym(m_types.unwrapNullable(c)) : sym;
    }
    if (n.kind == SymTypeKind::NullChecked) {
        const SymTypeNode inner = m_symTypes.get(n.elem);
        if (inner.kind == SymTypeKind::TypeParam) {
            const TypeId c = lookupConcreteIfNotErased(n.elem);
            if (m_types.isValid(c)) {
                return concreteSym(isNullCheckOpaque(c) ? c : m_types.unwrapNullable(c));
            }
        } else if (inner.kind == SymTypeKind::Nullable && m_symTypes.get(inner.elem).kind == SymTypeKind::TypeParam) {
            const TypeId c = lookupConcreteIfNotErased(inner.elem);
            if (m_types.isValid(c)) {
                const TypeId nc = m_types.isNullable(c) ? c : m_types.internNullable(c);
                return concreteSym(isNullCheckOpaque(nc) ? nc : m_types.unwrapNullable(nc));
            }
        }
    }
    return sym;
}

bool TypeChecker::symTypesEqual(SymTypeId a, SymTypeId b) {
    if (!m_symTypes.isValid(a) || !m_symTypes.isValid(b)) {
        return false;
    }
    while (m_symTypes.get(a).kind == SymTypeKind::Sam) {
        a = m_symTypes.get(a).elem;
    }
    while (m_symTypes.get(b).kind == SymTypeKind::Sam) {
        b = m_symTypes.get(b).elem;
    }
    a = unfoldNonErasedSymParam(a);
    b = unfoldNonErasedSymParam(b);
    if (!m_symTypes.isValid(a) || !m_symTypes.isValid(b)) {
        return false;
    }
    const SymTypeNode na = m_symTypes.get(a);
    const SymTypeNode nb = m_symTypes.get(b);
    if (na.kind == SymTypeKind::Unknown || na.kind == SymTypeKind::InstDependent || nb.kind == SymTypeKind::Unknown || nb.kind == SymTypeKind::InstDependent) {
        return false;
    }
    if (a == b) {
        return !m_symTypes.containsUnproven(a);
    }
    // 归一化 Concrete(T?) 与 Nullable(Concrete(T))
    if (na.kind == SymTypeKind::Concrete && m_types.isValid(na.concreteType) && m_types.isNullable(na.concreteType)) {
        const SymTypeId normA = m_symTypes.internNullable(concreteSym(m_types.unwrapNullable(na.concreteType)));
        if (normA != a) {
            return symTypesEqual(normA, b);
        }
    }
    if (nb.kind == SymTypeKind::Concrete && m_types.isValid(nb.concreteType) && m_types.isNullable(nb.concreteType)) {
        const SymTypeId normB = m_symTypes.internNullable(concreteSym(m_types.unwrapNullable(nb.concreteType)));
        if (normB != b) {
            return symTypesEqual(a, normB);
        }
    }
    if (na.kind != nb.kind) {
        return false;
    }
    switch (na.kind) {
    case SymTypeKind::Concrete:
        return na.concreteType == nb.concreteType;
    case SymTypeKind::TypeParam:
        return na.paramDecl == nb.paramDecl && na.paramIndex == nb.paramIndex && na.isOwnerParam == nb.isOwnerParam;
    case SymTypeKind::Nullable:
    case SymTypeKind::NonNull:
    case SymTypeKind::NullChecked:
    case SymTypeKind::BuiltinArray:
    case SymTypeKind::Range:
    case SymTypeKind::RawArray:
        return symTypesEqual(na.elem, nb.elem);
    case SymTypeKind::InlineArray:
        return na.arrayLen == nb.arrayLen && symTypesEqual(na.elem, nb.elem);
    case SymTypeKind::Generic:
        if (na.declMangle != nb.declMangle || na.args.size() != nb.args.size()) {
            return false;
        }
        for (size_t i = 0; i < na.args.size(); ++i) {
            if (!symTypesEqual(na.args[i], nb.args[i])) {
                return false;
            }
        }
        return true;
    case SymTypeKind::Function:
        if (na.args.size() != nb.args.size() || !symTypesEqual(na.ret, nb.ret)) {
            return false;
        }
        for (size_t i = 0; i < na.args.size(); ++i) {
            if (!symTypesEqual(na.args[i], nb.args[i])) {
                return false;
            }
        }
        return true;
    default:
        return false;
    }
}

bool TypeChecker::isSymSubtype(SymTypeId actual, SymTypeId expected) {
    std::unordered_set<SymTypeId> visiting;
    return isSymSubtypeImpl(actual, expected, visiting);
}

bool TypeChecker::isSymSubtypeImpl(SymTypeId actual, SymTypeId expected, std::unordered_set<SymTypeId>& visiting) {
    if (!m_symTypes.isValid(actual) || !m_symTypes.isValid(expected)) {
        return false;
    }
    while (m_symTypes.get(actual).kind == SymTypeKind::Sam) {
        actual = m_symTypes.get(actual).elem;
    }
    while (m_symTypes.get(expected).kind == SymTypeKind::Sam) {
        expected = m_symTypes.get(expected).elem;
    }
    actual = unfoldNonErasedSymParam(actual);
    expected = unfoldNonErasedSymParam(expected);
    if (!m_symTypes.isValid(actual) || !m_symTypes.isValid(expected)) {
        return false;
    }
    const SymTypeNode na = m_symTypes.get(actual);
    const SymTypeNode ne = m_symTypes.get(expected);
    if (na.kind == SymTypeKind::Unknown || na.kind == SymTypeKind::InstDependent || ne.kind == SymTypeKind::Unknown || ne.kind == SymTypeKind::InstDependent) {
        return false;
    }
    if (actual == expected) {
        return !m_symTypes.containsUnproven(actual);
    }
    // 底层类型 Nothing 与 Nothing?
    if (na.kind == SymTypeKind::Concrete && na.concreteType == m_types.nothingType()) {
        return true;
    }
    if ((na.kind == SymTypeKind::Concrete && na.concreteType == m_types.nullableNothingType()) ||
        (na.kind == SymTypeKind::Nullable && m_symTypes.get(na.elem).kind == SymTypeKind::Concrete && m_symTypes.get(na.elem).concreteType == m_types.nothingType())) {
        return isSymProvablyNullable(expected);
    }
    // 归一化 Concrete(T?) 到 Nullable(...)
    if (na.kind == SymTypeKind::Concrete && m_types.isValid(na.concreteType) && m_types.isNullable(na.concreteType)) {
        const SymTypeId normA = m_symTypes.internNullable(concreteSym(m_types.unwrapNullable(na.concreteType)));
        if (normA != actual) {
            return isSymSubtypeImpl(normA, expected, visiting);
        }
    }
    if (ne.kind == SymTypeKind::Concrete && m_types.isValid(ne.concreteType) && m_types.isNullable(ne.concreteType)) {
        const SymTypeId normE = m_symTypes.internNullable(concreteSym(m_types.unwrapNullable(ne.concreteType)));
        if (normE != expected) {
            return isSymSubtypeImpl(actual, normE, visiting);
        }
    }

    // 两侧均为 Nullable 时，拆壳比较内部
    if (na.kind == SymTypeKind::Nullable) {
        return ne.kind == SymTypeKind::Nullable && isSymSubtypeImpl(na.elem, ne.elem, visiting);
    }
    // 右侧为 Nullable，左侧非显式 Nullable（可能是非空类型，也可能是无约束擦除形参或 NullChecked）
    if (ne.kind == SymTypeKind::Nullable) {
        if (isSymSubtypeImpl(actual, ne.elem, visiting)) {
            return true;
        }
        // 仅当左侧是擦除形参或 NullChecked 时，其声明上界本身可能是可空类型（含无约束擦除形参的隐式上界 AnyRef?）
        if (na.kind != SymTypeKind::TypeParam && na.kind != SymTypeKind::NullChecked) {
            return false;
        }
    }

    // 左侧为 NullChecked(X)：X~ 总是 X 的子类型（要么收窄为非空，要么保持 X），但不保证非空
    if (na.kind == SymTypeKind::NullChecked) {
        return isSymSubtypeImpl(na.elem, expected, visiting);
    }
    // 右侧为 NullChecked(E)：仅当左侧为同核心的 NonNull(A) 或更窄时成立
    if (ne.kind == SymTypeKind::NullChecked) {
        if (na.kind == SymTypeKind::NonNull) {
            return isSymSubtypeImpl(actual, m_symTypes.nonNull(ne.elem), visiting);
        }
        return false;
    }

    // 收集擦除形参的声明上界（按声明文件解析 AstTypeName，禁止使用当前触发实例的具体类型）
    auto collectErasedParamBounds = [&](SymTypeId tpSym, bool forceNonNull) -> std::vector<SymTypeId> {
        std::vector<SymTypeId> bounds;
        const SymTypeNode& tn = m_symTypes.get(tpSym);
        bool foundScope = false;
        bool hasExplicitNonValueBound = false;
        for (size_t si = m_symTypeParamStack.size(); si > 0u; --si) {
            const auto& sc = m_symTypeParamStack[si - 1u];
            if (sc.frame.decl != tn.paramDecl) {
                continue;
            }
            for (const auto& [pname, psym] : sc.bindings) {
                if (psym != tpSym) {
                    continue;
                }
                foundScope = true;
                const std::string declFile = sc.declFiles.contains(pname) ? sc.declFiles.at(pname) : m_currentFile;
                if (auto ait = sc.declBoundAsts.find(pname); ait != sc.declBoundAsts.end()) {
                    for (const AstTypeName* btn : ait->second) {
                        if (btn == nullptr) {
                            continue;
                        }
                        if (btn->typeArgs.empty() && !btn->isFuncType && !btn->isReceiverFuncType && btn->name == "AnyValue") {
                            continue;
                        }
                        SymTypeId bs = resolveSymTypeName(*btn, declFile);
                        if (m_symTypes.isValid(bs) && !m_symTypes.containsUnproven(bs)) {
                            hasExplicitNonValueBound = true;
                            bounds.push_back(forceNonNull ? m_symTypes.nonNull(bs) : bs);
                        }
                    }
                }
                if (!hasExplicitNonValueBound) {
                    if (auto bit = sc.declBounds.find(pname); bit != sc.declBounds.end() && m_types.isValid(bit->second)) {
                        hasExplicitNonValueBound = true;
                        SymTypeId bs = concreteSym(bit->second);
                        bounds.push_back(forceNonNull ? m_symTypes.nonNull(bs) : bs);
                    }
                }
                break;
            }
            if (foundScope) {
                break;
            }
        }
        // 凡被擦除共享的形参必为引用类型：非空形态（isNonNullParam 或 NonNull(P)）必 <: AnyRef，无约束形态必 <: AnyRef?
        const SymTypeId anyRefSym = concreteSym(m_types.anyRefType());
        if (forceNonNull || tn.isNonNullParam) {
            bounds.push_back(anyRefSym);
        } else {
            bounds.push_back(m_symTypes.internNullable(anyRefSym));
        }
        return bounds;
    };

    // 左侧为 NonNull(P)：P! <: P 恒成立，且 P! <: nonNull(upperBound(P))（含 AnyRef）
    if (na.kind == SymTypeKind::NonNull) {
        if (isSymSubtypeImpl(na.elem, expected, visiting)) {
            return true;
        }
        if (m_symTypes.get(na.elem).kind == SymTypeKind::TypeParam && visiting.insert(actual).second) {
            for (SymTypeId bSym : collectErasedParamBounds(na.elem, true)) {
                if (isSymSubtypeImpl(bSym, expected, visiting)) {
                    visiting.erase(actual);
                    return true;
                }
            }
            visiting.erase(actual);
        }
        return false;
    }

    // 左侧为擦除形参 P：只能通过声明上界证明 P <: expected
    if (na.kind == SymTypeKind::TypeParam) {
        if (!visiting.insert(actual).second) {
            return false;
        }
        for (SymTypeId bSym : collectErasedParamBounds(actual, false)) {
            if (isSymSubtypeImpl(bSym, expected, visiting)) {
                visiting.erase(actual);
                return true;
            }
        }
        visiting.erase(actual);
        return false;
    }

    // 右侧为擦除形参或 NonNull(形参)：任何具体/结构类型都不能无条件成为任意形参的子类型
    if (ne.kind == SymTypeKind::TypeParam || ne.kind == SymTypeKind::NonNull) {
        return false;
    }

    // 右侧为具体 AnyRef：任何非空引用类型均为其子类型
    if (ne.kind == SymTypeKind::Concrete && ne.concreteType == m_types.anyRefType()) {
        if (m_symTypes.containsUnproven(actual)) {
            return false;
        }
        switch (na.kind) {
        case SymTypeKind::Concrete:
            return m_types.isSubtype(na.concreteType, m_types.anyRefType());
        case SymTypeKind::BuiltinArray:
        case SymTypeKind::Function:
            return true;
        case SymTypeKind::Generic: {
            const TypeId canon = findCanonBySymDecl(na.declMangle);
            return m_types.isValid(canon) && m_types.isReference(canon);
        }
        default:
            return false;
        }
    }

    // 右侧为泛型类型（含接口）：泛型参数不变，沿实际类型及其声明父接口提取实参并逐位校验相等
    if (ne.kind == SymTypeKind::Generic) {
        std::vector<SymTypeId> actualArgs;
        if (!extractSymArgsByDecl(actual, ne.declMangle, actualArgs) || actualArgs.size() != ne.args.size()) {
            return false;
        }
        for (size_t i = 0; i < ne.args.size(); ++i) {
            if (!symTypesEqual(actualArgs[i], ne.args[i])) {
                return false;
            }
        }
        return true;
    }

    // 右侧为非泛型 Concrete（类、值类型、或非泛型接口）
    if (ne.kind == SymTypeKind::Concrete) {
        if (na.kind == SymTypeKind::Concrete) {
            return m_types.isSubtype(na.concreteType, ne.concreteType);
        }
        if (na.kind == SymTypeKind::Generic || na.kind == SymTypeKind::BuiltinArray) {
            const std::string dm = (na.kind == SymTypeKind::BuiltinArray) ? std::string("std.Array") : na.declMangle;
            const TypeId canon = findCanonBySymDecl(dm);
            return m_types.isValid(canon) && !m_symTypes.containsUnproven(actual) && m_types.isSubtype(canon, ne.concreteType);
        }
        return false;
    }

    // 数组、区间、原始数组、函数类型均为不变
    if (na.kind == SymTypeKind::BuiltinArray && ne.kind == SymTypeKind::BuiltinArray) {
        return symTypesEqual(na.elem, ne.elem);
    }
    if (na.kind == SymTypeKind::InlineArray && ne.kind == SymTypeKind::InlineArray) {
        return na.arrayLen == ne.arrayLen && symTypesEqual(na.elem, ne.elem);
    }
    if ((na.kind == SymTypeKind::Range && ne.kind == SymTypeKind::Range) || (na.kind == SymTypeKind::RawArray && ne.kind == SymTypeKind::RawArray)) {
        return symTypesEqual(na.elem, ne.elem);
    }
    if (na.kind == SymTypeKind::Function && ne.kind == SymTypeKind::Function) {
        return symTypesEqual(actual, expected);
    }
    return false;
}

void TypeChecker::checkSymAssignRelation(SymTypeId actualSym, SymTypeId expectedSym, TypeId actualType, TypeId expectedType) {
    if (!hasErasedSymParamInScope()) {
        return;
    }
    if (m_types.isValid(actualType) && actualType == m_types.nothingType()) {
        return;
    }
    if (m_types.isValid(expectedType) && expectedType == m_types.unitType() && m_types.isValid(actualType) && actualType == m_types.unitType()) {
        return;
    }
    if (!m_symTypes.isValid(expectedSym) && m_types.isValid(expectedType)) {
        expectedSym = independentConcreteSym(expectedType);
    }
    if (!m_symTypes.isValid(actualSym) && m_types.isValid(actualType)) {
        actualSym = independentConcreteSym(actualType);
    }
    if (!isSymSubtype(actualSym, expectedSym)) {
        m_state.bodyRelations.emplace_back(actualSym, expectedSym);
    }
}

void TypeChecker::checkExprSymRelation(const HirExpr& expr, SymTypeId expectedSym, TypeId expectedType) {
    if (!hasErasedSymParamInScope()) {
        return;
    }
    if (!m_types.isValid(expr.type) || expr.type == m_types.nothingType()) {
        return;
    }
    if (m_types.isValid(expectedType) && !m_types.isSubtype(expr.type, expectedType)) {
        return;
    }
    if (!m_symTypes.isValid(expectedSym) && m_types.isValid(expectedType)) {
        expectedSym = independentConcreteSym(expectedType);
    }
    // 分支表达式在期望类型下可能由不同形参分支共同满足声明级上界（如 A: Base 与 B: Base 流入 Base），逐分支判定以避免误报
    if (expr.kind == HirExpr::Kind::If && expr.thenBranch && expr.elseBranch) {
        checkExprSymRelation(*expr.thenBranch, expectedSym, expectedType);
        checkExprSymRelation(*expr.elseBranch, expectedSym, expectedType);
        return;
    }
    if (expr.kind == HirExpr::Kind::When && !expr.whenEntries.empty()) {
        for (const auto& entry : expr.whenEntries) {
            if (entry.body) {
                checkExprSymRelation(*entry.body, expectedSym, expectedType);
            }
        }
        return;
    }
    if (expr.kind == HirExpr::Kind::Block && expr.tailExpr) {
        checkExprSymRelation(*expr.tailExpr, expectedSym, expectedType);
        return;
    }
    if (expr.kind == HirExpr::Kind::Elvis && expr.object && expr.fallbackExpr) {
        const TypeId lt = expr.object->type;
        if (m_types.isValid(lt) && lt != m_types.nothingType() && lt != m_types.nullableNothingType()) {
            TypeId okT = INVALID_TYPE_ID;
            TypeId errT = INVALID_TYPE_ID;
            const bool isResultLhs = extractResultTypes(lt, okT, errT);
            const SymTypeId lhsUnwrappedSym = safeReceiverSymType(*expr.object, isResultLhs);
            checkSymAssignRelation(lhsUnwrappedSym, expectedSym, isResultLhs ? okT : m_types.unwrapNullable(lt), expectedType);
        }
        checkExprSymRelation(*expr.fallbackExpr, expectedSym, expectedType);
        return;
    }
    checkSymAssignRelation(symTypeOf(expr), expectedSym, expr.type, expectedType);
}

SymTypeId TypeChecker::makeOwnerSelfSymType(TypeId canonTid, const AstTypeDecl& decl) {
    if (!m_types.isValid(canonTid)) {
        return INVALID_SYM_TYPE_ID;
    }
    const TypeInfo& ti = m_types.get(canonTid);
    if (ti.genericBaseName.empty() || decl.typeParams.empty()) {
        return concreteSym(canonTid);
    }
    std::vector<SymTypeId> args;
    args.reserve(decl.typeParams.size());
    for (size_t i = 0; i < decl.typeParams.size(); ++i) {
        args.push_back(m_symTypes.internTypeParam(symDeclOf(&decl), true, static_cast<uint32_t>(i)));
    }
    return m_symTypes.internGeneric(symDeclMangleOf(canonTid), args);
}

void TypeChecker::populateSymBindingsForView(StructMeta& vmeta, TypeId canonTid, TypeId viewTid, const AstTypeDecl& decl, const std::vector<TypeId>& rawArgs, const std::string& file) {
    (void)viewTid;
    auto cit = m_structs.find(canonTid);
    if (cit == m_structs.end()) {
        return;
    }
    const auto& cmeta = cit->second;
    std::vector<SymTypeId> viewOwnerSyms;
    viewOwnerSyms.reserve(rawArgs.size());
    for (TypeId ra : rawArgs) {
        viewOwnerSyms.push_back(concreteSym(ra));
    }
    for (const auto& [pname, pm] : cmeta.props) {
        if (!m_symTypes.isValid(pm.symType) || m_symTypes.containsUnproven(pm.symType)) {
            continue;
        }
        if (vmeta.logicalFieldTypes.contains(pname)) {
            continue;
        }
        TypeId resolved = symTypeToTypeId(pm.symType, symDeclOf(&decl), rawArgs, decl.loc, file);
        if (m_types.isValid(resolved)) {
            vmeta.logicalFieldTypes[pname] = resolved;
        }
    }
    (void)viewOwnerSyms;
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
    // 统一从正式类型检查保留的 SymType 构造声明级逻辑契约键（无论全特化、共享还是拆分实例均保留 #param:<i>）
    // 声明级契约只能引用本声明自身的形参；其余形参已脱离原声明，与来源未知同样处理
    const SymDeclScope declScope{SymDeclFrame{symDeclOfType(canon), true}};
    auto fmtDecl = [&](SymTypeId sid) -> std::string { return m_symTypes.format(sid, false, m_types, declScope); };
    auto own = [&](SymTypeId sid) -> SymTypeId { return m_symTypes.isValid(sid) && !m_symTypes.isClosedOver(sid, declScope) ? m_symTypes.unknown() : sid; };
    auto formatSubField = [&](const StructFieldInfo& ownerField, SymTypeId ownerSym, uint32_t relOffset, TypeId sfConcrete) -> std::string {
        if (!m_symTypes.isValid(ownerSym)) {
            out.hasUnprovenEvidence = true;
            return "#unknown";
        }
        if (m_symTypes.containsUnknown(ownerSym)) {
            out.hasUnprovenEvidence = true;
            return fmtDecl(ownerSym);
        }
        if (m_symTypes.containsInstDependent(ownerSym)) {
            out.needsInstanceRepKey = true;
            return fmtDecl(ownerSym);
        }
        const auto& node = m_symTypes.get(ownerSym);
        if (!m_symTypes.dependsOnTypeParam(ownerSym)) {
            return m_types.logicalTypeKey(sfConcrete, true);
        }
        if (node.kind == SymTypeKind::InlineArray) {
            return fmtDecl(node.elem);
        }
        if (node.kind == SymTypeKind::Nullable && m_types.isValid(ownerField.type)) {
            const TypeInfo& oti = m_types.get(ownerField.type);
            if (oti.isNullableValue && relOffset == oti.nullableHasOffset) {
                return m_types.logicalTypeKey(m_types.booleanType(), true);
            }
            return fmtDecl(node.elem);
        }
        if (node.kind == SymTypeKind::Generic && m_types.isValid(ownerField.type)) {
            TypeId fc = m_types.canonicalOf(ownerField.type);
            auto fsit = m_structs.find(fc);
            if (fsit != m_structs.end()) {
                const SymDeclId fieldDecl = symDeclOfType(fc);
                const TypeInfo& fti = m_types.get(fc);
                for (size_t ffi = 0; ffi < fti.fields.size(); ++ffi) {
                    const auto& ff = fti.fields[ffi];
                    uint32_t nextOff = (ffi + 1u < fti.fields.size()) ? fti.fields[ffi + 1u].offset : fti.size;
                    if (relOffset >= ff.offset && relOffset < nextOff) {
                        SymTypeId fSym = (ffi < fsit->second.fieldSymTypes.size()) ? fsit->second.fieldSymTypes[ffi] : INVALID_SYM_TYPE_ID;
                        if (m_symTypes.isValid(fSym)) {
                            // 仅做只读替身展开，不修改表（buildGenericDeclLogicalKeys 为 const）
                            std::function<std::string(SymTypeId)> fmtSub = [&](SymTypeId cur) -> std::string {
                                if (!m_symTypes.isValid(cur)) {
                                    out.complete = false;
                                    return "#invalid";
                                }
                                const auto& cn = m_symTypes.get(cur);
                                switch (cn.kind) {
                                case SymTypeKind::Concrete:
                                    return m_types.logicalTypeKey(cn.concreteType, true);
                                case SymTypeKind::TypeParam: {
                                    // 字段类型声明的形参必须由字段的实参替换，缺少实参时不得以同编号形参充当本声明的形参
                                    const SymTypeId argSym = cn.paramDecl == fieldDecl && cn.paramIndex < node.args.size() ? own(node.args[cn.paramIndex]) : m_symTypes.unknown();
                                    if (m_symTypes.containsUnknown(argSym)) {
                                        out.hasUnprovenEvidence = true;
                                    } else if (m_symTypes.containsInstDependent(argSym)) {
                                        out.needsInstanceRepKey = true;
                                    }
                                    return fmtDecl(argSym);
                                }
                                case SymTypeKind::Nullable:
                                    return fmtSub(cn.elem) + "?";
                                case SymTypeKind::NonNull:
                                case SymTypeKind::NullChecked:
                                    // 去空后的字段类型取决于实参自身是否可空，此处只读展开不作推导
                                    out.hasUnprovenEvidence = true;
                                    return "#unknown";
                                case SymTypeKind::InlineArray:
                                    return "InlineArray<" + fmtSub(cn.elem) + "," + std::to_string(cn.arrayLen) + ">";
                                case SymTypeKind::Range:
                                    return "Range<" + fmtSub(cn.elem) + ">";
                                case SymTypeKind::RawArray:
                                    return "RawArray<" + fmtSub(cn.elem) + ">";
                                case SymTypeKind::BuiltinArray:
                                    return "std.Array<" + fmtSub(cn.elem) + ">";
                                case SymTypeKind::Generic: {
                                    std::string s = cn.declMangle + "<";
                                    for (size_t gi = 0; gi < cn.args.size(); ++gi) {
                                        if (gi > 0) {
                                            s += ",";
                                        }
                                        s += fmtSub(cn.args[gi]);
                                    }
                                    s += ">";
                                    return s;
                                }
                                case SymTypeKind::Function: {
                                    std::string s = std::string(cn.isSuspendFunc ? "suspend " : "") + (cn.isReceiverFunc ? "recv(" : "(");
                                    for (size_t pi = 0; pi < cn.args.size(); ++pi) {
                                        if (pi > 0) {
                                            s += ",";
                                        }
                                        s += fmtSub(cn.args[pi]);
                                    }
                                    s += ")->" + fmtSub(cn.ret);
                                    return "(" + s + ")";
                                }
                                case SymTypeKind::InstDependent:
                                    out.needsInstanceRepKey = true;
                                    return "#inst-dep";
                                case SymTypeKind::Unknown:
                                    out.hasUnprovenEvidence = true;
                                    return "#unknown";
                                default:
                                    return fmtDecl(cur);
                                }
                            };
                            return fmtSub(fSym);
                        }
                        break;
                    }
                }
            }
        }
        return fmtDecl(ownerSym);
    };

    if (auto sit = m_structs.find(canon); sit != m_structs.end()) {
        const auto& sm = sit->second;
        if (sm.superIfaceSymTypes.size() == ti.implementedInterfaces.size()) {
            for (SymTypeId rawSym : sm.superIfaceSymTypes) {
                const SymTypeId sSym = own(rawSym);
                if (!m_symTypes.isValid(sSym) || m_symTypes.containsUnknown(sSym)) {
                    out.hasUnprovenEvidence = true;
                    out.implementedIfaceKeys.push_back(m_symTypes.isValid(sSym) ? fmtDecl(sSym) : "#unknown");
                } else if (m_symTypes.containsInstDependent(sSym)) {
                    out.hasUnprovenEvidence = true;
                    out.implementedIfaceKeys.push_back(fmtDecl(sSym));
                } else {
                    out.implementedIfaceKeys.push_back(fmtDecl(sSym));
                }
            }
        } else {
            out.hasUnprovenEvidence = true;
            for (size_t ii = 0; ii < ti.implementedInterfaces.size(); ++ii) {
                out.implementedIfaceKeys.push_back("#unknown:iface:" + std::to_string(ii));
            }
        }
        std::sort(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end());
        out.implementedIfaceKeys.erase(std::unique(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end()), out.implementedIfaceKeys.end());

        std::unordered_set<uint32_t> instDepFieldOffsets;
        std::unordered_set<uint32_t> unknownFieldOffsets;
        if (ti.kind == TypeKind::Class || ti.kind == TypeKind::Struct) {
            out.fieldKeys.reserve(ti.fields.size());
            std::vector<SymTypeId> resolvedFieldSyms(ti.fields.size(), INVALID_SYM_TYPE_ID);
            for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
                const auto& f = ti.fields[fi];
                SymTypeId fSym = (fi < sm.fieldSymTypes.size()) ? sm.fieldSymTypes[fi] : INVALID_SYM_TYPE_ID;
                if (!m_symTypes.isValid(fSym)) {
                    if (auto pit = sm.props.find(f.name); pit != sm.props.end()) {
                        fSym = pit->second.symType;
                    }
                }
                fSym = own(fSym);
                resolvedFieldSyms[fi] = fSym;
                if (!m_symTypes.isValid(fSym)) {
                    // 缺失证据保守标记 unproven：合法源码仍可冷装载，热替换与同空间重装须拒绝
                    out.hasUnprovenEvidence = true;
                    out.fieldKeys.push_back("#invalid:" + f.name);
                    unknownFieldOffsets.insert(f.offset);
                    continue;
                }
                if (m_symTypes.containsUnknown(fSym)) {
                    out.hasUnprovenEvidence = true;
                    out.fieldKeys.push_back("#unknown:" + f.name);
                    unknownFieldOffsets.insert(f.offset);
                    continue;
                }
                if (m_symTypes.containsInstDependent(fSym)) {
                    out.fieldKeys.push_back("#inst-dep:" + f.name);
                    out.needsInstanceRepKey = true;
                    instDepFieldOffsets.insert(f.offset);
                    continue;
                }
                out.fieldKeys.push_back(fmtDecl(fSym));
            }
            out.subFieldKeys.reserve(ti.subFields.size());
            for (size_t sfi = 0; sfi < ti.subFields.size(); ++sfi) {
                const auto& sf = ti.subFields[sfi];
                size_t ownerIdx = ti.fields.size();
                for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
                    uint32_t nextOff = (fi + 1u < ti.fields.size()) ? ti.fields[fi + 1u].offset : ti.size;
                    if (sf.offset >= ti.fields[fi].offset && sf.offset < nextOff) {
                        ownerIdx = fi;
                        break;
                    }
                }
                if (ownerIdx < ti.fields.size() && unknownFieldOffsets.contains(ti.fields[ownerIdx].offset)) {
                    out.subFieldKeys.push_back("#unknown:" + std::to_string(sfi));
                    continue;
                }
                if (ownerIdx < ti.fields.size() && instDepFieldOffsets.contains(ti.fields[ownerIdx].offset)) {
                    out.subFieldKeys.push_back("#inst-dep:" + std::to_string(sfi));
                    continue;
                }
                if (ownerIdx < ti.fields.size()) {
                    out.subFieldKeys.push_back(formatSubField(ti.fields[ownerIdx], resolvedFieldSyms[ownerIdx], sf.offset - ti.fields[ownerIdx].offset, sf.type));
                } else {
                    out.subFieldKeys.push_back(m_types.logicalTypeKey(sf.type, true));
                }
            }
        } else if (ti.kind == TypeKind::Enum) {
            out.enumVariantFieldKeys.resize(ti.enumVariants.size());
            for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
                const auto& ev = ti.enumVariants[vi];
                for (size_t efi = 0; efi < ev.fields.size(); ++efi) {
                    SymTypeId eSym = (vi < sm.enumVariantFieldSymTypes.size() && efi < sm.enumVariantFieldSymTypes[vi].size()) ? own(sm.enumVariantFieldSymTypes[vi][efi]) : INVALID_SYM_TYPE_ID;
                    if (!m_symTypes.isValid(eSym)) {
                        out.hasUnprovenEvidence = true;
                        out.enumVariantFieldKeys[vi].push_back("#invalid:" + ev.fields[efi].name);
                        continue;
                    }
                    if (m_symTypes.containsUnknown(eSym)) {
                        out.hasUnprovenEvidence = true;
                        out.enumVariantFieldKeys[vi].push_back("#unknown:" + ev.fields[efi].name);
                        continue;
                    }
                    if (m_symTypes.containsInstDependent(eSym)) {
                        out.enumVariantFieldKeys[vi].push_back("#inst-dep:" + ev.fields[efi].name);
                        out.needsInstanceRepKey = true;
                        continue;
                    }
                    out.enumVariantFieldKeys[vi].push_back(fmtDecl(eSym));
                }
            }
            for (size_t sfi = 0; sfi < ti.subFields.size(); ++sfi) {
                out.subFieldKeys.push_back(out.hasUnprovenEvidence ? ("#unknown:" + std::to_string(sfi)) : (out.needsInstanceRepKey ? ("#inst-dep:" + std::to_string(sfi)) : m_types.logicalTypeKey(ti.subFields[sfi].type, true)));
            }
        }
        return out;
    }

    if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
        const auto& im = iit->second;
        if (im.superIfaceSymTypes.size() == im.allSupers.size()) {
            for (SymTypeId rawSym : im.superIfaceSymTypes) {
                const SymTypeId sSym = own(rawSym);
                if (!m_symTypes.isValid(sSym) || m_symTypes.containsUnproven(sSym)) {
                    out.hasUnprovenEvidence = true;
                    out.implementedIfaceKeys.push_back(m_symTypes.isValid(sSym) ? fmtDecl(sSym) : "#unknown");
                } else {
                    out.implementedIfaceKeys.push_back(fmtDecl(sSym));
                }
            }
        } else {
            out.hasUnprovenEvidence = true;
            for (size_t ii = 0; ii < im.allSupers.size(); ++ii) {
                out.implementedIfaceKeys.push_back("#unknown:iface:" + std::to_string(ii));
            }
        }
        std::sort(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end());
        out.implementedIfaceKeys.erase(std::unique(out.implementedIfaceKeys.begin(), out.implementedIfaceKeys.end()), out.implementedIfaceKeys.end());
        out.superIfaceKeys = out.implementedIfaceKeys;
        out.ifaceSlotParamKeys.resize(im.slots.size());
        out.ifaceSlotRetKeys.resize(im.slots.size());
        for (size_t si = 0; si < im.slots.size(); ++si) {
            const auto& sl = im.slots[si];
            if (si < im.slotParamSymTypes.size() && im.slotParamSymTypes[si].size() == sl.paramTypes.size()) {
                for (SymTypeId rawSym : im.slotParamSymTypes[si]) {
                    const SymTypeId pSym = own(rawSym);
                    if (!m_symTypes.isValid(pSym) || m_symTypes.containsUnproven(pSym)) {
                        out.hasUnprovenEvidence = true;
                        out.ifaceSlotParamKeys[si].push_back(m_symTypes.isValid(pSym) ? fmtDecl(pSym) : "#invalid");
                    } else {
                        out.ifaceSlotParamKeys[si].push_back(fmtDecl(pSym));
                    }
                }
            } else {
                out.hasUnprovenEvidence = true;
                for (size_t pi = 0; pi < sl.paramTypes.size(); ++pi) {
                    out.ifaceSlotParamKeys[si].push_back("#unknown:slotparam:" + std::to_string(pi));
                }
            }
            const SymTypeId rSym = si < im.slotRetSymTypes.size() ? own(im.slotRetSymTypes[si]) : INVALID_SYM_TYPE_ID;
            if (m_symTypes.isValid(rSym)) {
                if (m_symTypes.containsUnproven(rSym)) {
                    out.hasUnprovenEvidence = true;
                }
                out.ifaceSlotRetKeys[si] = fmtDecl(rSym);
            } else {
                out.hasUnprovenEvidence = true;
                out.ifaceSlotRetKeys[si] = "#unknown:slotret";
            }
        }
        return out;
    }

    out.complete = false;
    return out;
}

// 在首次特化前记录父接口的符号实参。声明图只依赖源码或归档中的类型头
void TypeChecker::collectSealedDeclarations() {
    m_sealedChildren.clear();
    m_sealedHashes.clear();
    std::unordered_map<std::string, const AstTypeDecl*> genericInterfaces;
    std::unordered_map<const AstTypeDecl*, std::string> modules;
    for (const auto& [file, paths] : m_typePaths) {
        const auto* scope = fileScopeByPath(file);
        for (const auto& [path, decl] : paths) {
            if (!decl->isSealed)
                continue;
            modules[decl] = scope ? scope->moduleName : m_moduleName;
            if (!decl->typeParams.empty())
                genericInterfaces[(scope ? scope->namespaceName : m_moduleName) + "." + path] = decl;
        }
    }
    if (modules.empty())
        return;

    auto collect = [&](const std::string& file, const std::string& path, const AstTypeDecl* decl) {
        if (decl->superInterfaces.empty())
            return;
        const auto* scope = fileScopeByPath(file);
        const SymEnvironment env(*this, {makeTypeSymParamScope(*decl, file, true)}, true);
        const SymDeclScope frames{{symDeclOf(decl), true}};
        for (const auto& super : decl->superInterfaces) {
            const auto pattern = resolveSymTypeName(super, file);
            const auto& node = m_symTypes.get(pattern);
            const AstTypeDecl* parent = nullptr;
            if (node.kind == SymTypeKind::Generic) {
                if (auto it = genericInterfaces.find(node.declMangle); it != genericInterfaces.end())
                    parent = it->second;
            } else if (node.kind == SymTypeKind::Concrete) {
                if (auto it = m_interfaces.find(node.concreteType); it != m_interfaces.end())
                    parent = it->second.astDecl;
            }
            if (!parent && !m_symTypes.isValid(pattern)) {
                // 局部实现可能引用外围函数的形参，仍须保留无法反推的分支
                if (const auto* tmpl = lookupGenericTypeTemplate(super.name, file))
                    parent = tmpl->astDecl;
            }
            if (!parent || !parent->isSealed || !modules.contains(parent))
                continue;
            if (modules.at(parent) != (scope ? scope->moduleName : m_moduleName)) {
                diagError(file, super.loc, "cannot inherit from sealed interface '" + parent->name + "' from another module");
                continue;
            }
            auto& edge = m_sealedChildren[parent].emplace_back();
            edge.child = decl;
            edge.args = node.args;
            edge.key = (scope ? scope->namespaceName : m_moduleName) + "." + path + ":" + m_symTypes.format(pattern, false, m_types, frames);
            auto boundKey = [&](const AstTypeName& bound) { return bound.name == "AnyValue" ? std::string("AnyValue") : m_symTypes.format(resolveSymTypeName(bound, file), false, m_types, frames); };
            for (const auto& p : decl->typeParams) {
                edge.key += "|";
                if (p.hasUpperBound)
                    edge.key += boundKey(p.upperBound);
                for (const auto& w : decl->whereConstraints)
                    if (w.paramName == p.name)
                        edge.key += "&" + boundKey(w.bound);
            }
        }
    };
    for (const auto& [file, paths] : m_typePaths)
        for (const auto& [path, decl] : paths)
            collect(file, path, decl);
    for (const auto& [file, decl] : localSupertypes())
        collect(file, "<local>." + decl->name, decl);
    // 归档中的摘要包含已剥离的分支。按声明名和形参位置排序，避免实例化次序进入更新契约
    auto fingerprint = [&](auto& visit, const AstTypeDecl* decl) -> uint64_t {
        if (auto it = m_sealedHashes.find(decl); it != m_sealedHashes.end())
            return it->second;
        if (decl->sealedHierarchyHash)
            return m_sealedHashes[decl] = decl->sealedHierarchyHash;
        m_sealedHashes[decl] = 0; // 循环继承由接口解析阶段诊断
        std::vector<uint64_t> children;
        if (auto it = m_sealedChildren.find(decl); it != m_sealedChildren.end()) {
            for (const auto& edge : it->second) {
                auto h = fnv1a64Str(edge.key);
                h = fnv1a64U64(static_cast<uint64_t>(edge.child->visibility), h);
                h = fnv1a64U64(static_cast<uint64_t>(edge.child->kind), h);
                if (edge.child->isSealed)
                    h = fnv1a64U64(visit(visit, edge.child), h);
                children.push_back(h);
            }
        }
        std::sort(children.begin(), children.end());
        auto hash = fnv1a64Str("sealed");
        for (auto child : children)
            hash = fnv1a64U64(child, hash);
        return m_sealedHashes[decl] = hash;
    };
    for (const auto& entry : modules)
        fingerprint(fingerprint, entry.first);
}

uint64_t TypeChecker::hashAccessContract(const AccessContract& contract, uint64_t seed) const {
    std::vector<std::string> keys;
    keys.reserve(contract.grants.size());
    for (const auto& grant : contract.grants) {
        std::string key;
        switch (grant.visibility) {
        case AstVisibility::Public:
            key = "pub";
            break;
        case AstVisibility::Internal:
            key = "int|" + accessGrantModule(grant) + (grant.isPublishedApi ? "|pubapi" : "|plain");
            break;
        case AstVisibility::Private:
            key = "priv|" + accessGrantModule(grant);
            if (m_types.isValid(grant.ownerType)) {
                key += "|" + m_types.get(m_types.canonicalOf(grant.ownerType)).mangleName;
            }
            break;
        }
        keys.push_back(std::move(key));
    }
    std::ranges::sort(keys);
    uint64_t h = fnv1a64U64(static_cast<uint64_t>(keys.size()), fnv1a64Str("access", seed));
    for (const auto& k : keys) {
        h = fnv1a64Str(k, h);
    }
    return h;
}

uint64_t TypeChecker::computeTypeLayoutHashImpl(const HirModule& mod, TypeId tid, std::unordered_set<TypeId>& visited, bool includeLogicalKey) const {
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
        if (includeLogicalKey) {
            h = fnv1a64Str(logicalTypeContractKey(ti.elemType, true), h);
        }
        if (isValueComposite(ti.elemType)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(mod, ti.elemType, visited, includeLogicalKey), h);
        }
    } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
        h = fnv1a64U64(ti.nullableHasOffset, h);
        if (includeLogicalKey) {
            h = fnv1a64Str(logicalTypeContractKey(ti.elemType, true), h);
        }
        if (isValueComposite(ti.elemType)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(mod, ti.elemType, visited, includeLogicalKey), h);
        }
    } else if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        TypeId arrElem = m_types.builtinArrayElemType(tid);
        h = fnv1a64U64(ti.elemStride, h);
        if (includeLogicalKey) {
            h = fnv1a64Str(logicalTypeContractKey(arrElem, true), h);
        }
        if (isValueComposite(arrElem)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(mod, arrElem, visited, includeLogicalKey), h);
        }
    }
    h = fnv1a64U64(ti.subFields.size(), h);
    for (size_t sfi = 0; sfi < ti.subFields.size(); ++sfi) {
        const auto& sf = ti.subFields[sfi];
        std::string sfKey = (hasGdk && sfi < gdk.subFieldKeys.size()) ? gdk.subFieldKeys[sfi] : (includeLogicalKey ? logicalTypeContractKey(sf.type, true) : std::string{});
        h = fnv1a64U64(sf.offset, h);
        h = fnv1a64U64(sf.count, h);
        h = fnv1a64U64(sf.stride, h);
        if (hasGdk || includeLogicalKey) {
            h = fnv1a64Str(sfKey, h);
        }
        if (isValueComposite(sf.type)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(mod, hasGdk ? m_types.canonicalOf(sf.type) : sf.type, visited, hasGdk ? false : includeLogicalKey), h);
        }
    }
    h = fnv1a64U64(ti.fields.size(), h);
    for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
        const auto& f = ti.fields[fi];
        std::string fKey = (hasGdk && fi < gdk.fieldKeys.size()) ? gdk.fieldKeys[fi] : (includeLogicalKey ? logicalTypeContractKey(f.type, true) : std::string{});
        h = fnv1a64Str(f.name + ":" + fKey, h);
        h = fnv1a64U64(f.offset, h);
        h = fnv1a64U64(f.explicitAlign, h);
        if (isValueComposite(f.type)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(mod, hasGdk ? m_types.canonicalOf(f.type) : f.type, visited, hasGdk ? false : includeLogicalKey), h);
        }
    }
    if (ti.kind == TypeKind::Interface) {
        if (auto iit = m_interfaces.find(canon); iit != m_interfaces.end()) {
            const auto& im = iit->second;
            h = fnv1a64U64(im.isSealed ? 1ULL : 0ULL, h);
            if (auto it = m_sealedHashes.find(im.astDecl); it != m_sealedHashes.end())
                h = fnv1a64U64(it->second, h);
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
                // 接口方法与访问器均须随接口槽保留完整访问契约（含权限等级、归属与 @PublishedApi）
                h = hashAccessContract(sl.access, h);
                if (sl.isSuspend)
                    h = fnv1a64Str("suspend", h);
                // 仅经接口调用的下游不必导入具体实现，须从最终分派槽核对插件插入的隐藏参数
                if (mod.hasPluginContexts) {
                    if (const auto* slot = mod.dispatchSlot(ti.typeHash, sl.slotIdx); slot && slot->contextType != INVALID_TYPE_ID) {
                        h = fnv1a64Str(logicalTypeContractKey(slot->contextType, true), fnv1a64Str("context", h));
                        if (isValueComposite(slot->contextType))
                            h = fnv1a64U64(computeTypeLayoutHashImpl(mod, slot->contextType, visited), h);
                    }
                }
                // 元素类型已在 List<T> 的逻辑键内，另记打包位置以区分普通列表形参
                if (sl.kind == InterfaceSlotSpec::Kind::Method) {
                    if (const auto* method = slotMethod(sl); method && method->varargParamIndex >= 0)
                        h = fnv1a64U64(static_cast<uint64_t>(method->varargParamIndex), fnv1a64Str("vararg", h));
                }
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
                std::string ek =
                    (hasGdk && vi < gdk.enumVariantFieldKeys.size() && efi < gdk.enumVariantFieldKeys[vi].size()) ? gdk.enumVariantFieldKeys[vi][efi] : (includeLogicalKey ? logicalTypeContractKey(ef.type, true) : std::string{});
                h = fnv1a64Str(ef.name + ":" + ek, h);
                h = fnv1a64U64(ef.offsetInEnum, h);
                if (isValueComposite(ef.type)) {
                    h = fnv1a64U64(computeTypeLayoutHashImpl(mod, hasGdk ? m_types.canonicalOf(ef.type) : ef.type, visited, hasGdk ? false : includeLogicalKey), h);
                }
            }
        }
    }
    visited.erase(tid);
    return h;
}

uint64_t TypeChecker::computeTypeLayoutHash(const HirModule& mod, TypeId tid) const {
    std::unordered_set<TypeId> visited;
    return computeTypeLayoutHashImpl(mod, tid, visited);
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

void TypeChecker::recordDepConstContract(const std::string& ownerModule, const std::string& contractKey, const ConstVal& cv, const std::string& useFile, std::vector<std::string>& origins) {
    if (ownerModule.empty() || ownerModule == m_moduleName)
        return;
    if (m_hirMod && std::ranges::find(origins, ownerModule) == origins.end())
        origins.push_back(ownerModule);
    if (m_suppressImportRecording || m_proof || m_collectTemplate || m_analyzingDemands || contractKey.empty()) {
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

// 模板的体契约属于声明，实例的物理符号与签名另行校验
std::string TypeChecker::genericFunctionOwner(TypeId owner) const {
    if (!m_types.isValid(owner))
        return {};
    const auto& type = m_types.get(m_types.canonicalOf(owner));
    return (type.genericDeclMangle.empty() ? type.mangleName : type.genericDeclMangle) + ".";
}

std::string TypeChecker::genericMethodKey(const GenericTypeTemplate& type, const AstFuncDecl& method) {
    if (method.typeParams.empty() || (method.visibility != AstVisibility::Public && !hasPublishedApiAnnotation(method.annotations, method.visibility, type.sourceFile)))
        return {};
    const auto& ns = type.ownerNamespace.empty() ? type.ownerModule : type.ownerNamespace;
    return genericFunctionKey("gfunc:" + ns + "::" + type.declMangle() + "." + method.name, method);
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
    mod.genericInstLogicalFields.clear();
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
        mod.interfaceContractHashes[canon] = computeTypeLayoutHash(mod, canon);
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
                auto dcit = m_typeCaptureDeclCounts.find(canon);
                for (size_t oi = 0; oi < sit->second.captureOrigins.size(); ++oi) {
                    auto cid = makeHirCaptureIdentity(sit->second.captureOrigins[oi], sit->second.enclosingSymScope);
                    if (dcit != m_typeCaptureDeclCounts.end() && oi < dcit->second.size()) {
                        cid.scopeDeclCount = dcit->second[oi];
                    }
                    cids.push_back(std::move(cid));
                }
                mod.typeCaptureIdentities[canon] = std::move(cids);
            }
        }
    }
    // 收集所有实际实例化过的拆分泛型实例及视图的逐字段逻辑类型，用于为每个实例生成独立的 rep-inst: 契约
    for (TypeId instTid : m_usedGenericInstTypes) {
        if (!m_types.isValid(instTid)) {
            continue;
        }
        TypeId canon = m_types.canonicalOf(instTid);
        auto gdit = mod.genericDeclLogicalKeys.find(canon);
        if (gdit == mod.genericDeclLogicalKeys.end() || !gdit->second.needsInstanceRepKey) {
            continue;
        }
        const TypeInfo& cti = m_types.get(canon);
        if (cti.kind != TypeKind::Class && cti.kind != TypeKind::Struct) {
            continue;
        }
        auto sit = m_structs.find(instTid);
        std::vector<TypeId> ftypes;
        ftypes.reserve(cti.fields.size());
        for (const auto& f : cti.fields) {
            ftypes.push_back(sit == m_structs.end() ? f.type : sit->second.logicalFieldType(f.name, f.type));
        }
        mod.genericInstLogicalFields.emplace(instTid, std::move(ftypes));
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
            // 隐藏参数未写入源码签名，共享实现的物理类型不能代替其完整的逻辑实参
            if (p.kind == HirParam::Kind::Context)
                hash = fnv1a64Str(logicalTypeContractKey(p.type, true), fnv1a64Str("context", hash));
            TypeId canonParam = m_types.canonicalOf(p.type);
            hash = fnv1a64Str(canonicalTypeSigString(canonParam), hash);
            hash = fnv1a64U64(computeTypeLayoutHash(mod, canonParam), hash);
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
                mod.exportedTypeContracts.push_back(HirContractEntry{m_moduleName, ti.mangleName, computeTypeLayoutHash(mod, canon)});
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
                mod.exportedTypeContracts.push_back(HirContractEntry{m_moduleName, ti.mangleName, computeTypeLayoutHash(mod, canon)});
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
            mod.importedTypeContracts.push_back(HirContractEntry{depOwnerMod, ti.mangleName, computeTypeLayoutHash(mod, canon)});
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
            (!m_types.isValid(sig.ownerStructType) || m_types.get(sig.ownerStructType).genericBaseName.empty()) && (!sig.astDecl || sig.astDecl->typeParams.empty())) {
            for (size_t i = 0; i < sig.paramDefaults.size(); ++i)
                if (const auto* expr = sig.paramDefaults[i]; expr && !interfaceDefaultMethod(sig))
                    exportBody(defaultContractKey(sig, i), [&] { return defaultFingerprint(*expr); });
            if (sig.isInline && sig.astDecl != nullptr)
                exportBody("inline:" + computeFuncExportSymbolKey(sig), [&] { return bodyFingerprint(*sig.astDecl); });
        }
    }
    auto exportFunctions = [&](const auto& groups, const std::string& owner) {
        for (const auto& [name, list] : groups)
            for (const auto& gf : list) {
                if (gf.isDep || gf.astDecl == nullptr || (gf.astDecl->visibility != AstVisibility::Public && !hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile)))
                    continue;
                std::string ns = gf.ownerNamespace.empty() ? m_moduleName : gf.ownerNamespace;
                std::string bkey = genericFunctionKey("gfunc:" + ns + "::" + owner + name, *gf.astDecl);
                exportBody(bkey, [&] { return bodyFingerprint(*gf.astDecl); });
                exportDefaults(bkey, gf.astDecl->params, receiverSlotCount(*gf.astDecl, !owner.empty()));
            }
    };
    exportFunctions(m_genericFuncs, {});
    exportFunctions(m_genericExtFuncs, {});
    // 泛型类型的成员体与默认值随类型模板导出，不依赖物化实例
    for (const auto& [tid, smeta] : m_structs)
        if (!smeta.isDep && (smeta.visibility == AstVisibility::Public || smeta.isPublishedApi) && m_types.get(tid).genericBaseName.empty())
            exportFunctions(smeta.genericMethods, m_types.get(tid).mangleName + ".");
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
            // 未物化的密封模板也有独立的层次契约，不与允许更新的普通方法体混合
            if (auto it = m_sealedHashes.find(&decl); it != m_sealedHashes.end())
                mod.exportedTypeContracts.push_back(HirContractEntry{m_moduleName, bkey, it->second});
            exportBody(bkey, [&] { return bodyFingerprint(decl); });
            exportDefaults(bkey + ".<init>", decl.primaryParams, 0);
            for (size_t i = 0; i < decl.secondaryCtors.size(); ++i)
                exportDefaults(bkey + ".<ctor" + std::to_string(i) + ">", decl.secondaryCtors[i].params, 0);
            for (size_t i = 0; i < decl.methods.size(); ++i) {
                if (auto key = genericMethodKey(gt, decl.methods[i]); !key.empty())
                    exportBody(key, [&] { return bodyFingerprint(decl.methods[i]); });
                exportDefaults(bkey + "." + decl.methods[i].name + "#" + std::to_string(i), decl.methods[i].params, receiverSlotCount(decl.methods[i], true));
            }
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
            uint64_t lhash = m_structs.contains(p.sharedCanonType) ? computeTypeLayoutHash(mod, p.sharedCanonType) : 0u;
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
        hc.layoutHash = computeTypeLayoutHash(mod, canon);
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
                    if ((msig.visibility == AstVisibility::Public || isDelegatedOrIfaceDefault) && !msig.isInline && !msig.isSuspend && !msig.isDep && !msig.isExtension && !msig.isMemberExtension) {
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
            if (m.isSuspend)
                continue;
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

    // 声明键与接口投影沿用同一元数写法。宿主可见性要求沿命名路径向上逐层成立
    auto publicParents = [&](const GenericTypeTemplate& gt) {
        auto paths = m_typePaths.find(gt.sourceFile);
        for (size_t end = gt.name.find('.'); end != std::string::npos; end = gt.name.find('.', end + 1)) {
            if (paths == m_typePaths.end())
                return false;
            auto outer = paths->second.find(gt.name.substr(0, end));
            if (outer == paths->second.end() || outer->second->visibility != AstVisibility::Public)
                return false;
        }
        return true;
    };
    const size_t firstGeneric = mod.hostTypeContracts.size();
    for (const auto& [name, declarations] : m_genericTypes) {
        if (m_moduleName == "std" && name == "Array")
            continue; // 内建 Array 使用专用结构节点
        for (const auto& gt : declarations) {
            if (gt.isDep || gt.astDecl == nullptr || gt.astDecl->visibility != AstVisibility::Public || (!gt.ownerModule.empty() && gt.ownerModule != m_moduleName) || !publicParents(gt))
                continue;
            const auto kind = gt.astDecl->kind;
            if (kind != AstTypeDeclKind::Class && kind != AstTypeDeclKind::Interface)
                continue;
            HostTypeContract hc;
            hc.qualifiedName = (gt.ownerNamespace.empty() ? m_moduleName : gt.ownerNamespace) + "." + gt.name + "/" + std::to_string(gt.astDecl->typeParams.size());
            if (!seenHostTypes.insert(hc.qualifiedName).second)
                continue;
            hc.kind = kind == AstTypeDeclKind::Class ? HostContractTypeKind::Class : HostContractTypeKind::Interface;
            hc.size = sizeof(void*);
            hc.align = alignof(void*);
            hc.flags = HOST_TYPE_FLAG_HAS_GC_REFS;
            mod.hostTypeContracts.push_back(std::move(hc));
        }
    }
    std::sort(mod.hostTypeContracts.begin() + firstGeneric, mod.hostTypeContracts.end(), [](const HostTypeContract& a, const HostTypeContract& b) { return a.qualifiedName < b.qualifiedName; });

    // 8. 按后端索引顺序登记本模块的 @Native 契约。函数别名须共用完整签名，每个注入值独占其绑定名
    std::unordered_map<std::string, size_t> seenNativeNames;
    auto registerNative = [&](HostNativeReq req, const auto& decl) {
        auto [it, inserted] = seenNativeNames.try_emplace(req.name, mod.nativeRequirements.size());
        if (inserted) {
            mod.nativeRequirements.push_back(std::move(req));
            return;
        }
        const auto& prior = mod.nativeRequirements[it->second];
        if (prior.isVal || req.isVal || prior.isSuspend != req.isSuspend || prior.paramTypeSigs != req.paramTypeSigs || prior.retTypeSig != req.retTypeSig)
            diagError(decl.sourceFile, decl.loc, "conflicting @Native('" + req.name + "') declarations in module '" + m_moduleName + "'");
    };
    for (const auto& hf : mod.functions) {
        if (hf.isBuiltin || !hf.isNative || hf.isImported) {
            continue;
        }
        HostNativeReq req;
        req.name = hf.nativeName;
        req.isVal = false;
        req.isSuspend = hf.isSuspend;
        req.paramTypeSigs.reserve(hf.params.size());
        for (const auto& p : hf.params) {
            req.paramTypeSigs.push_back(m_types.hostTypeSigOf(p.type));
        }
        req.retTypeSig = m_types.hostTypeSigOf(hf.returnType);
        registerNative(std::move(req), hf);
    }
    for (const auto& hg : mod.globals) {
        if (!hg.isNative) {
            continue;
        }
        HostNativeReq req;
        req.name = hg.nativeName;
        req.isVal = true;
        req.retTypeSig = m_types.hostTypeSigOf(hg.type);
        registerNative(std::move(req), hg);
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
        he.isSuspend = sig.isSuspend;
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

std::unique_ptr<HirExpr> TypeChecker::buildArrayAllocHir(TypeId arrTid, std::unique_ptr<HirExpr> sizeHir, const SourceLoc& loc, SymTypeId elemSym) {
    const auto arraySym = m_symTypes.isValid(elemSym) ? m_symTypes.internBuiltinArray(elemSym) : INVALID_SYM_TYPE_ID;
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
            call->castTargetSym = arraySym;
            call->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{{}, m_funcSigs[allocFnId].paramTypes, {}, arrTid});
            call->type = m_funcSigs[allocFnId].returnType;
            call->callArgs.push_back(HirCallArgInit{0u, std::move(sizeHir)});
            return wrapUncheckedRefCastIfNeeded(std::move(call), arrTid);
        }
    }
    auto alloc = std::make_unique<HirExpr>();
    alloc->kind = HirExpr::Kind::RawArrayAlloc;
    alloc->loc = loc;
    alloc->type = arrTid;
    alloc->castTargetSym = arraySym;
    alloc->operand = std::move(sizeHir);
    return alloc;
}

std::unique_ptr<HirExpr> TypeChecker::buildCompactArrayFromElems(TypeId elemType, const std::vector<AstCallArgView>& varargViews, bool returnArrayType, const SourceLoc& callLoc, SymTypeId declaredElemSym) {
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

    auto containerSym = [&](SymTypeId es) { return (returnArrayType || !m_types.isValid(listIfaceTid)) ? m_symTypes.internBuiltinArray(es) : m_symTypes.internGeneric("std.List", {es}); };

    if (varargViews.empty()) {
        auto alloc = buildArrayAllocHir(arrTid, makeIntLit(0ULL, callLoc), callLoc, declaredElemSym);
        auto res = coerceExprToType(std::move(alloc), retType, callLoc, nullptr);
        if (m_symTypeActive && res != nullptr) {
            res->symType = containerSym(m_symTypes.isValid(declaredElemSym) ? declaredElemSym : independentConcreteSym(elemType));
        }
        return res;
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
    SymTypeId elemSym = INVALID_SYM_TYPE_ID;
    auto mergeElemSym = [&](SymTypeId cand) {
        if (!m_symTypeActive) {
            return;
        }
        SymTypeId norm = m_symTypes.isValid(cand) ? cand : m_symTypes.unknown();
        if (!m_symTypes.isValid(elemSym)) {
            elemSym = norm;
        } else {
            elemSym = commonBranchSymType(elemSym, norm, elemType);
        }
    };
    auto extractSpreadElemSym = [&](SymTypeId spSym) -> SymTypeId {
        if (!m_symTypes.isValid(spSym)) {
            return m_symTypes.unknown();
        }
        SymTypeId u = m_symTypes.unwrapNullable(spSym);
        const auto& sn = m_symTypes.get(u);
        if (sn.kind == SymTypeKind::InlineArray || sn.kind == SymTypeKind::Range || sn.kind == SymTypeKind::RawArray || sn.kind == SymTypeKind::BuiltinArray) {
            return sn.elem;
        }
        if (sn.kind == SymTypeKind::Generic && !sn.args.empty()) {
            return sn.args[0];
        }
        return m_symTypes.containsUnknown(spSym) ? m_symTypes.unknown() : (m_symTypes.containsInstDependent(spSym) ? m_symTypes.instDependent() : independentConcreteSym(elemType));
    };
    // 数组字面量的元素类型以声明为准；vararg 容器还要供调用点推断类型实参，保留各实参自身的来源
    auto resultElemSym = [&]() {
        if (returnArrayType && m_symTypes.isValid(declaredElemSym)) {
            return declaredElemSym;
        }
        return m_symTypes.isValid(elemSym) ? elemSym : independentConcreteSym(elemType);
    };

    const bool passExpElem = !m_symTypeActive || m_symTypes.isValid(declaredElemSym) || isExactValueType(elemType);
    const TypeId checkExpElem = passExpElem ? elemType : INVALID_TYPE_ID;
    const SymTypeId checkExpSym = m_symTypes.isValid(declaredElemSym) ? declaredElemSym : (isExactValueType(elemType) ? concreteSym(elemType) : INVALID_SYM_TYPE_ID);
    for (const auto& av : varargViews) {
        if (!av.isSpread) {
            auto argHir = checkExpr(*av.value, checkExpElem, false, checkExpSym);
            if (m_types.isValid(elemType) && m_types.isValid(argHir->type) && !m_types.isSubtype(argHir->type, elemType) && argHir->type != m_types.nothingType()) {
                diagError(m_currentFile, av.loc, "element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(argHir->type) + "'");
            } else if (m_symTypes.isValid(declaredElemSym)) {
                checkExprSymRelation(*argHir, declaredElemSym, elemType);
            }
            mergeElemSym(argHir ? argHir->symType : INVALID_SYM_TYPE_ID);
            PackedItem it;
            it.kind = PackedItem::Kind::Single;
            it.loc = av.loc;
            it.expr = coerceExprToType(std::move(argHir), elemType, av.loc, nullptr);
            items.push_back(std::move(it));
            staticTotal += 1ULL;
            continue;
        }
        auto spreadHir = checkExpr(*av.value, INVALID_TYPE_ID, false);
        const SymTypeId spreadElemSym = extractSpreadElemSym(spreadHir ? spreadHir->symType : INVALID_SYM_TYPE_ID);
        mergeElemSym(spreadElemSym);
        if (m_symTypes.isValid(declaredElemSym)) {
            checkSymAssignRelation(spreadElemSym, declaredElemSym, INVALID_TYPE_ID, elemType);
        }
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
        blk->stmts.push_back(makeVarDecl(arrLocal, "__vararg_arr", arrTid, true, buildArrayAllocHir(arrTid, makeIntLit(staticTotal, callLoc), callLoc, resultElemSym()), callLoc));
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
        if (m_symTypeActive) {
            const SymTypeId cs = containerSym(resultElemSym());
            blk->tailExpr->symType = cs;
            blk->symType = cs;
        }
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
        blk->stmts.push_back(makeVarDecl(arrLocal, "__vararg_arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(totalLocal, m_types.intType(), callLoc), callLoc, resultElemSym()), callLoc));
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
        if (m_symTypeActive) {
            const SymTypeId cs = containerSym(resultElemSym());
            blk->tailExpr->symType = cs;
            blk->symType = cs;
        }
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
    blk->stmts.push_back(makeVarDecl(outArrLocal, "__vararg_arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(finalLenLocal, m_types.intType(), callLoc), callLoc, resultElemSym()), callLoc));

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
    if (m_symTypeActive) {
        const SymTypeId cs = containerSym(resultElemSym());
        blk->tailExpr->symType = cs;
        blk->symType = cs;
    }
    return blk;
}

std::unique_ptr<HirExpr> TypeChecker::buildVarargListExpr(TypeId elemType, const std::vector<AstCallArgView>& varargViews, const SourceLoc& callLoc, SymTypeId declaredElemSym) {
    return buildCompactArrayFromElems(elemType, varargViews, false, callLoc, declaredElemSym);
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

    auto child = [&](const std::string& part) { return resolveLogicalTypeSignature(part, preferFile); };
    auto nullable = [&](TypeId base) {
        if (!m_types.isValid(base))
            return INVALID_TYPE_ID;
        return verifyRoundTrip(m_types.internNullable(base));
    };

    // 先确定最外层的括号边界，再判断问号属于函数还是返回值
    const bool isSuspend = sig.starts_with("SuspendFn(") || sig.starts_with("SuspendReceiverFn(");
    const bool isRecv = sig.starts_with("ReceiverFn(") || sig.starts_with("SuspendReceiverFn(");
    const bool function = isSuspend || isRecv || sig.starts_with("Fn(");
    if (sig.back() == '?' && !function) {
        if (sig.starts_with("(") && sig.ends_with(")?"))
            return nullable(child(sig.substr(1u, sig.size() - 3u)));
        return nullable(child(sig.substr(0, sig.size() - 1)));
    }
    if (function) {
        size_t openPos = sig.find('(');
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
            TypeId pt = child(ps);
            if (!m_types.isValid(pt)) {
                return INVALID_TYPE_ID;
            }
            paramTids.push_back(pt);
        }
        TypeId retTid = child(sig.substr(closePos + 3u));
        if (!m_types.isValid(retTid)) {
            return INVALID_TYPE_ID;
        }
        TypeId tid = verifyRoundTrip(m_types.internFunction(paramTids, retTid, isRecv, isSuspend));
        // 归档裁剪后，推导属性、返回值或委托可能只在逻辑签名中保留挂起能力
        if (isSuspend && m_hirMod && m_types.isValid(tid))
            m_hirMod->usesSuspend = true;
        return tid;
    }

    if (sig.starts_with("InlineArray<") && sig.back() == '>') {
        std::vector<std::string> parts;
        if (!splitTopLevelLogicalArgs(std::string_view(sig.data() + 12u, sig.size() - 13u), parts, false) || parts.size() != 2u) {
            return INVALID_TYPE_ID;
        }
        TypeId elemTid = child(parts[0]);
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
        TypeId elemTid = child(sig.substr(6u, sig.size() - 7u));
        return m_types.isValid(elemTid) ? verifyRoundTrip(m_types.internRange(elemTid)) : INVALID_TYPE_ID;
    }
    if (sig.starts_with("RawArray<") && sig.back() == '>') {
        TypeId elemTid = child(sig.substr(9u, sig.size() - 10u));
        return m_types.isValid(elemTid) ? verifyRoundTrip(m_types.internRawArray(elemTid)) : INVALID_TYPE_ID;
    }
    if (sig.starts_with("Array<") && sig.back() == '>') {
        std::vector<std::string> parts;
        if (!splitTopLevelLogicalArgs(std::string_view(sig.data() + 6u, sig.size() - 7u), parts, true) || parts.size() != 1u) {
            return INVALID_TYPE_ID;
        }
        TypeId elemTid = child(parts[0]);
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
                TypeId at = child(as);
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
            std::string stripped = ti.mangleName;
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
            // 首个逻辑类型已由签名解析器实例化为精确视图。隔离证明中不能用 isDep 或物理编码名推断接收者
            const bool genericOwner = m_types.isValid(ownerTid) && !m_types.get(ownerTid).genericBaseName.empty();
            if (genericOwner && (rawArgs.empty() || rawArgs.front() != ownerTid))
                return;
            for (const auto& [fname, flist] : groups) {
                (void)fname;
                for (const auto& gf : flist) {
                    if (gf.ownerModule != probe.moduleName || gf.sourceFile != probe.targetFile || gf.astDecl == nullptr || gf.astDecl->loc.offset != probe.targetOffset) {
                        continue;
                    }
                    std::string ns = gf.ownerNamespace.empty() ? gf.ownerModule : gf.ownerNamespace;
                    const auto ownerPrefix = genericFunctionOwner(ownerTid);
                    if ("gfunc:" + ns + "::" + ownerPrefix + gf.astDecl->name == expectedKeyPrefix) {
                        if (genericOwner)
                            rawArgs.erase(rawArgs.begin());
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
        sig.isSuspend = calleeFn.isSuspend;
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
        hf.isSuspend = calleeFn.isSuspend;
        hf.name = "__ykdev_probe_fn_" + std::to_string(pi);
        hf.returnType = m_types.unitType();
        hf.localCount = 0u;
        hf.body = std::move(blk);
        mod.functions.push_back(std::move(hf));
    }
}

} // namespace yk
