#include "frontend/typechecker.hpp"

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

const TypeChecker::GenericTypeTemplate* TypeChecker::lookupGenericTypeTemplate(const std::string& queryName, const std::string& file) const {
    if (queryName.empty()) {
        return nullptr;
    }
    const FileScope* fs = file.empty() ? currentFileScope() : fileScopeByPath(file);
    if (fs == nullptr) {
        fs = currentFileScope();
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
            int prio = matchSymbolInFileScope(fs, gt.name, gt.ownerModule, gt.ownerNamespace, gt.ownerFileId, gt.astDecl->visibility, gt.isPublishedApi, queryName);
            if (prio > bestPrio) {
                bestPrio = prio;
                best = &gt;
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

bool TypeChecker::canPreMaterializeSharedGeneric(const GenericTypeTemplate& gt) const {
    if (gt.astDecl == nullptr || gt.astDecl->typeParams.empty()) {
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
    if (!m_types.isValid(tid)) {
        return "<invalid>";
    }
    TypeId canon = m_types.canonicalOf(tid);
    const TypeInfo& ti = m_types.get(canon);
    switch (ti.kind) {
    case TypeKind::Nullable:
        return canonicalTypeSigString(ti.elemType) + "?";
    case TypeKind::InlineArray:
        return "InlineArray<" + canonicalTypeSigString(ti.elemType) + "," + std::to_string(ti.arrayLen) + ">";
    case TypeKind::Range:
        return "Range<" + canonicalTypeSigString(ti.elemType) + ">";
    case TypeKind::RawArray:
        return "RawArray<" + canonicalTypeSigString(ti.elemType) + ">";
    case TypeKind::Function: {
        std::string s = "(";
        for (size_t i = 0; i < ti.funcParamTypes.size(); ++i) {
            if (i > 0) {
                s += ",";
            }
            s += canonicalTypeSigString(ti.funcParamTypes[i]);
        }
        s += ")->" + canonicalTypeSigString(ti.funcReturnType);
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

uint64_t TypeChecker::computeTypeLayoutHashImpl(TypeId tid, std::unordered_set<TypeId>& visited) const {
    if (!m_types.isValid(tid)) {
        return 0;
    }
    TypeId canon = m_types.canonicalOf(tid);
    const TypeInfo& ti = m_types.get(canon);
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
    if (!visited.insert(canon).second) {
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
        h = fnv1a64Str(canonicalTypeSigString(ti.elemType), h);
        if (isValueComposite(ti.elemType)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(ti.elemType, visited), h);
        }
    } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
        h = fnv1a64U64(ti.nullableHasOffset, h);
        h = fnv1a64Str(canonicalTypeSigString(ti.elemType), h);
        if (isValueComposite(ti.elemType)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(ti.elemType, visited), h);
        }
    }
    h = fnv1a64U64(ti.subFields.size(), h);
    for (const auto& sf : ti.subFields) {
        h = fnv1a64U64(sf.offset, h);
        h = fnv1a64U64(sf.count, h);
        h = fnv1a64U64(sf.stride, h);
        h = fnv1a64Str(canonicalTypeSigString(sf.type), h);
        if (isValueComposite(sf.type)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(sf.type, visited), h);
        }
    }
    h = fnv1a64U64(ti.fields.size(), h);
    for (const auto& f : ti.fields) {
        h = fnv1a64Str(f.name + ":" + canonicalTypeSigString(f.type), h);
        h = fnv1a64U64(f.offset, h);
        h = fnv1a64U64(f.explicitAlign, h);
        if (isValueComposite(f.type)) {
            h = fnv1a64U64(computeTypeLayoutHashImpl(f.type, visited), h);
        }
    }
    if (ti.kind == TypeKind::Enum) {
        h = fnv1a64U64(ti.enumVariants.size(), h);
        for (const auto& ev : ti.enumVariants) {
            h = fnv1a64Str(ev.name, h);
            h = fnv1a64U64(ev.ordinal, h);
            h = fnv1a64U64(ev.size, h);
            h = fnv1a64U64(ev.refOffsets.size(), h);
            for (uint32_t ero : ev.refOffsets) {
                h = fnv1a64U64(ero, h);
            }
            for (const auto& ef : ev.fields) {
                h = fnv1a64Str(ef.name + ":" + canonicalTypeSigString(ef.type), h);
                h = fnv1a64U64(ef.offsetInEnum, h);
                if (isValueComposite(ef.type)) {
                    h = fnv1a64U64(computeTypeLayoutHashImpl(ef.type, visited), h);
                }
            }
        }
    }
    visited.erase(canon);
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
    if (ownerModule.empty() || ownerModule == m_moduleName || contractKey.empty()) {
        return;
    }
    const FileScope* useFs = useFile.empty() ? currentFileScope() : fileScopeByPath(useFile);
    if (useFs != nullptr && useFs->isDep) {
        return;
    }
    recordImportedBodyContract(ownerModule, contractKey, computeConstValHash(cv));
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

    auto visitLValue = [&](auto& selfExpr, const HirLValue& lv) -> void {
        visitType(visitType, lv.rootType);
        if (lv.rootExpr) {
            selfExpr(selfExpr, *lv.rootExpr);
        }
        for (const auto& st : lv.steps) {
            visitType(visitType, st.resultType);
            if (st.indexExpr) {
                selfExpr(selfExpr, *st.indexExpr);
            }
            for (const auto& ia : st.indexArgs) {
                if (ia) {
                    selfExpr(selfExpr, *ia);
                }
            }
        }
    };

    auto visitExpr = [&](auto& selfExpr, const HirExpr& e) -> void {
        visitType(visitType, e.type);
        visitType(visitType, e.castTargetType);
        visitType(visitType, e.closureEnvType);
        if (e.object) {
            selfExpr(selfExpr, *e.object);
        }
        if (e.indexExpr) {
            selfExpr(selfExpr, *e.indexExpr);
        }
        if (e.safeAction) {
            selfExpr(selfExpr, *e.safeAction);
        }
        if (e.fallbackExpr) {
            selfExpr(selfExpr, *e.fallbackExpr);
        }
        for (const auto& a : e.enumPayloadArgs) {
            if (a) {
                selfExpr(selfExpr, *a);
            }
        }
        if (e.operand) {
            selfExpr(selfExpr, *e.operand);
        }
        if (e.lhs) {
            selfExpr(selfExpr, *e.lhs);
        }
        if (e.rhs) {
            selfExpr(selfExpr, *e.rhs);
        }
        for (const auto& ca : e.callArgs) {
            if (ca.value) {
                selfExpr(selfExpr, *ca.value);
            }
            if (ca.isMutPtr) {
                visitLValue(selfExpr, ca.mutPtrLValue);
            }
        }
        if (e.isMutatingCall) {
            visitLValue(selfExpr, e.mutatingLValue);
        }
        if (e.arrayInitBody) {
            selfExpr(selfExpr, *e.arrayInitBody);
        }
        for (const auto& ae : e.arrayElems) {
            if (ae) {
                selfExpr(selfExpr, *ae);
            }
        }
        if (e.closureFunc) {
            for (const auto& p : e.closureFunc->params) {
                visitType(visitType, p.type);
            }
            visitType(visitType, e.closureFunc->returnType);
            if (e.closureFunc->body) {
                selfExpr(selfExpr, *e.closureFunc->body);
            }
        }
        for (const auto& c : e.closureCaptureExprs) {
            if (c) {
                selfExpr(selfExpr, *c);
            }
        }
        if (e.cond) {
            selfExpr(selfExpr, *e.cond);
        }
        if (e.thenBranch) {
            selfExpr(selfExpr, *e.thenBranch);
        }
        if (e.elseBranch) {
            selfExpr(selfExpr, *e.elseBranch);
        }
        if (e.whenSubject) {
            selfExpr(selfExpr, *e.whenSubject);
        }
        for (const auto& we : e.whenEntries) {
            for (const auto& c : we.conditions) {
                visitType(visitType, c.targetType);
                if (c.expr) {
                    selfExpr(selfExpr, *c.expr);
                }
            }
            if (we.body) {
                selfExpr(selfExpr, *we.body);
            }
        }
        for (const auto& s : e.stmts) {
            if (!s) {
                continue;
            }
            visitType(visitType, s->varType);
            visitType(visitType, s->forElemType);
            visitType(visitType, s->forIterObjType);
            for (const auto& d : s->destructureItems) {
                visitType(visitType, d.varType);
            }
            if (s->value) {
                selfExpr(selfExpr, *s->value);
            }
            if (s->kind == HirStmt::Kind::Assign || s->kind == HirStmt::Kind::IncDec) {
                visitLValue(selfExpr, s->lvalue);
            }
            if (s->cond) {
                selfExpr(selfExpr, *s->cond);
            }
            if (s->body) {
                selfExpr(selfExpr, *s->body);
            }
            if (s->iterable) {
                selfExpr(selfExpr, *s->iterable);
            }
            if (s->localFunc) {
                for (const auto& p : s->localFunc->params) {
                    visitType(visitType, p.type);
                }
                visitType(visitType, s->localFunc->returnType);
                if (s->localFunc->body) {
                    selfExpr(selfExpr, *s->localFunc->body);
                }
            }
            if (s->expr) {
                selfExpr(selfExpr, *s->expr);
            }
        }
        if (e.tailExpr) {
            selfExpr(selfExpr, *e.tailExpr);
        }
        if (e.returnValue) {
            selfExpr(selfExpr, *e.returnValue);
        }
        for (const auto& te : e.templateExprs) {
            if (te) {
                selfExpr(selfExpr, *te);
            }
        }
    };

    for (const auto& g : mod.globals) {
        visitType(visitType, g.type);
        if (g.initExpr) {
            visitExpr(visitExpr, *g.initExpr);
        }
    }
    for (const auto& hf : mod.functions) {
        if (hf.isImported || hf.isBuiltin || hf.isPrelude) {
            continue;
        }
        for (const auto& p : hf.params) {
            visitType(visitType, p.type);
        }
        visitType(visitType, hf.returnType);
        if (hf.body) {
            visitExpr(visitExpr, *hf.body);
        }
    }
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
        (void)instantiateGenericType(bn, sharedArgs, gt->astDecl->loc, gt->sourceFile);
    }
    drainPendingGenericInstantiations(mod);
}

void TypeChecker::finalizeModuleContractsAndImports(HirModule& mod) {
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
            sig.sigHash = computeFuncSigHash(sig);
            m_funcSigs.push_back(sig);

            HirFunction hf;
            hf.id = getFid;
            hf.loc = gi.loc;
            hf.sourceFile = m_sourceFile;
            hf.ownerNamespace = ns;
            hf.name = sig.name;
            hf.returnType = gi.type;
            hf.isExprBody = true;
            hf.isExported = true;
            hf.exportSymbolKey = sig.exportSymbolKey;
            hf.sigHash = sig.sigHash;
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
            sig.sigHash = computeFuncSigHash(sig);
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
            hf.isExported = true;
            hf.exportSymbolKey = sig.exportSymbolKey;
            hf.sigHash = sig.sigHash;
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
        sig.sigHash = computeFuncSigHash(sig);
        m_funcSigs.push_back(sig);

        HirFunction hf;
        hf.id = getFid;
        hf.loc = SourceLoc{1, 1, 0, 0};
        hf.sourceFile = m_sourceFile;
        hf.ownerNamespace = ns;
        hf.name = sig.name;
        hf.returnType = tid;
        hf.isExprBody = true;
        hf.isExported = true;
        hf.exportSymbolKey = sig.exportSymbolKey;
        hf.sigHash = sig.sigHash;
        auto sRef = std::make_unique<HirExpr>();
        sRef->kind = HirExpr::Kind::GetSingleton;
        sRef->symbolId = meta.singletonId;
        sRef->type = tid;
        hf.body = std::move(sRef);
        mod.functions.push_back(std::move(hf));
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
        bool isDepFunc = sig.isDep;
        std::string depMod = sig.ownerModule;
        if (!isDepFunc && m_types.isValid(sig.ownerStructType)) {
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
                    isDepFunc = true;
                    depMod = ownerMod;
                    sig.isDep = true;
                    sig.ownerModule = ownerMod;
                    sig.ownerNamespace = ownerNs;
                }
            }
        }
        if (isDepFunc) {
            if (sig.isInline) {
                continue;
            }
            hf.isImported = true;
            hf.importModule = depMod;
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
    collectUsedImportedTypes(mod);
    std::unordered_set<std::string> seenImpTypes;
    for (TypeId tid : m_recordedImportedTypes) {
        TypeId canon = m_types.canonicalOf(tid);
        auto sit = m_structs.find(canon);
        if (sit == m_structs.end() || !sit->second.isDep || sit->second.ownerModule.empty() || sit->second.ownerModule == m_moduleName) {
            continue;
        }
        if (sit->second.visibility != AstVisibility::Public && !sit->second.isPublishedApi) {
            continue;
        }
        const TypeInfo& ti = m_types.get(canon);
        std::string dedup = sit->second.ownerModule + "|" + ti.mangleName;
        if (seenImpTypes.insert(dedup).second) {
            mod.importedTypeContracts.push_back(HirContractEntry{sit->second.ownerModule, ti.mangleName, computeTypeLayoutHash(canon)});
            usedDepModules.insert(sit->second.ownerModule);
        }
    }

    // 5. 导出与导入内联/泛型体契约
    std::unordered_set<std::string> seenExpBodies;
    for (const auto& sig : m_funcSigs) {
        if (sig.isDep || !sig.isInline || sig.astDecl == nullptr) {
            continue;
        }
        if (sig.visibility == AstVisibility::Public || sig.isPublishedApi) {
            std::string bkey = "inline:" + computeFuncExportSymbolKey(sig);
            if (seenExpBodies.insert(bkey).second) {
                mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, bkey, sig.astDecl->bodyTokenHash});
            }
        }
    }
    for (const auto& [name, list] : m_genericFuncs) {
        for (const auto& gf : list) {
            if (gf.isDep || gf.astDecl == nullptr) {
                continue;
            }
            bool pubApi = hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile);
            if (gf.astDecl->visibility == AstVisibility::Public || pubApi) {
                std::string ns = gf.ownerNamespace.empty() ? m_moduleName : gf.ownerNamespace;
                std::string bkey = "gfunc:" + ns + "::" + name + "#" + std::to_string(gf.astDecl->params.size());
                if (seenExpBodies.insert(bkey).second) {
                    mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, bkey, gf.astDecl->bodyTokenHash});
                }
            }
        }
    }
    for (const auto& [name, list] : m_genericExtFuncs) {
        for (const auto& gf : list) {
            if (gf.isDep || gf.astDecl == nullptr) {
                continue;
            }
            bool pubApi = hasPublishedApiAnnotation(gf.astDecl->annotations, gf.astDecl->visibility, gf.sourceFile);
            if (gf.astDecl->visibility == AstVisibility::Public || pubApi) {
                std::string ns = gf.ownerNamespace.empty() ? m_moduleName : gf.ownerNamespace;
                std::string bkey = "gfunc:" + ns + "::ext." + gf.astDecl->receiverType.name + "." + name + "#" + std::to_string(gf.astDecl->params.size());
                if (seenExpBodies.insert(bkey).second) {
                    mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, bkey, gf.astDecl->bodyTokenHash});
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
            if (gt.astDecl->visibility == AstVisibility::Public || gt.isPublishedApi) {
                std::string ns = gt.ownerNamespace.empty() ? m_moduleName : gt.ownerNamespace;
                std::string bkey = "gtype:" + ns + "::" + gt.name;
                if (seenExpBodies.insert(bkey).second) {
                    mod.exportedBodyContracts.push_back(HirContractEntry{m_moduleName, bkey, gt.astDecl->bodyTokenHash});
                }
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
}

std::unique_ptr<HirExpr> TypeChecker::buildVarargListExpr(TypeId elemType, const std::vector<AstCallArgView>& varargViews, const SourceLoc& callLoc) {
    // 构造 ArrayList<elemType>，依次加入每个普通实参或展开 *list 实参
    TypeId arrListTid = instantiateGenericType("ArrayList", {elemType}, callLoc, m_currentFile);
    if (!m_types.isValid(arrListTid)) {
        diagError(m_currentFile, callLoc, "vararg requires standard library 'ArrayList<T>'");
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = callLoc;
        err->type = m_types.invalidType();
        return err;
    }
    TypeId canonArrList = m_types.canonicalOf(arrListTid);
    auto sit = m_structs.find(canonArrList);
    if (sit == m_structs.end() || sit->second.primaryCtorFuncId == INVALID_LIR_ID) {
        diagError(m_currentFile, callLoc, "cannot construct 'ArrayList' for vararg");
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = callLoc;
        err->type = m_types.invalidType();
        return err;
    }
    uint32_t addFuncId = INVALID_LIR_ID;
    auto addIt = sit->second.methodOverloads.find("add");
    if (addIt != sit->second.methodOverloads.end()) {
        for (uint32_t mid : addIt->second) {
            if (m_funcSigs[mid].paramTypes.size() == 2) {
                addFuncId = mid;
                break;
            }
        }
    }
    if (addFuncId == INVALID_LIR_ID) {
        diagError(m_currentFile, callLoc, "'ArrayList' missing 'add' method for vararg packing");
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = callLoc;
        err->type = m_types.invalidType();
        return err;
    }

    TypeId listIfaceTid = instantiateGenericType("List", {elemType}, callLoc, m_currentFile);
    TypeId retType = m_types.isValid(listIfaceTid) ? listIfaceTid : arrListTid;

    auto blk = std::make_unique<HirExpr>();
    blk->kind = HirExpr::Kind::Block;
    blk->loc = callLoc;
    blk->type = retType;

    uint32_t listLocalId = allocLocalId();
    auto ctorCall = std::make_unique<HirExpr>();
    ctorCall->kind = HirExpr::Kind::Call;
    ctorCall->loc = callLoc;
    ctorCall->symbolId = sit->second.primaryCtorFuncId;
    ctorCall->type = arrListTid;
    // 若 ArrayList 主构造带默认参数（如 initialCapacity: Int = 8），补齐默认值
    const auto& ctorSig = m_funcSigs[sit->second.primaryCtorFuncId];
    for (size_t pi = 0; pi < ctorSig.paramTypes.size(); ++pi) {
        if (pi < ctorSig.paramDefaults.size() && ctorSig.paramDefaults[pi] != nullptr) {
            auto defVal = checkExpr(*ctorSig.paramDefaults[pi], ctorSig.paramTypes[pi], false);
            ctorCall->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(defVal), true});
        }
    }

    auto varDecl = std::make_unique<HirStmt>();
    varDecl->kind = HirStmt::Kind::VarDecl;
    varDecl->loc = callLoc;
    varDecl->varId = listLocalId;
    varDecl->varName = "__vararg_list";
    varDecl->varType = arrListTid;
    varDecl->isVal = true;
    varDecl->value = std::move(ctorCall);
    blk->stmts.push_back(std::move(varDecl));

    const TypeId addParamType = m_funcSigs[addFuncId].paramTypes[1];

    auto makeAddStmt = [&](std::unique_ptr<HirExpr> elemVal, const SourceLoc& loc) {
        auto addCall = std::make_unique<HirExpr>();
        addCall->kind = HirExpr::Kind::MethodCall;
        addCall->loc = loc;
        addCall->symbolId = addFuncId;
        addCall->type = m_funcSigs[addFuncId].returnType;
        auto lref = std::make_unique<HirExpr>();
        lref->kind = HirExpr::Kind::LocalRef;
        lref->loc = loc;
        lref->symbolId = listLocalId;
        lref->type = arrListTid;
        addCall->object = std::move(lref);
        elemVal = coerceExprToType(std::move(elemVal), addParamType, loc, nullptr);
        elemVal = wrapUncheckedRefCastIfNeeded(std::move(elemVal), addParamType);
        addCall->callArgs.push_back(HirCallArgInit{1u, std::move(elemVal)});
        auto st = std::make_unique<HirStmt>();
        st->kind = HirStmt::Kind::Expr;
        st->loc = loc;
        st->expr = std::move(addCall);
        blk->stmts.push_back(std::move(st));
    };

    for (const auto& av : varargViews) {
        if (av.isSpread) {
            auto spreadHir = checkExpr(*av.value, INVALID_TYPE_ID, false);
            TypeId spType = spreadHir->type;
            if (!m_types.isValid(spType)) {
                continue;
            }
            const TypeInfo& spInfo = m_types.get(spType);
            // 分支 1：InlineArray<U, N> 原生定长连续数组展开
            if (spInfo.kind == TypeKind::InlineArray) {
                if (m_types.isValid(elemType) && !m_types.isSubtype(spInfo.elemType, elemType)) {
                    diagError(m_currentFile, av.loc, "spread InlineArray element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(spInfo.elemType) + "'");
                    continue;
                }
                uint32_t spLocal = allocLocalId();
                auto spDecl = std::make_unique<HirStmt>();
                spDecl->kind = HirStmt::Kind::VarDecl;
                spDecl->loc = av.loc;
                spDecl->varId = spLocal;
                spDecl->varName = "__spread_arr";
                spDecl->varType = spType;
                spDecl->isVal = true;
                spDecl->value = std::move(spreadHir);
                blk->stmts.push_back(std::move(spDecl));

                uint32_t idxLocal = allocLocalId();
                auto idxInit = std::make_unique<HirExpr>();
                idxInit->kind = HirExpr::Kind::IntLit;
                idxInit->loc = av.loc;
                idxInit->type = m_types.intType();
                idxInit->rawIntBits = 0;
                auto idxDecl = std::make_unique<HirStmt>();
                idxDecl->kind = HirStmt::Kind::VarDecl;
                idxDecl->loc = av.loc;
                idxDecl->varId = idxLocal;
                idxDecl->varName = "__spread_i";
                idxDecl->varType = m_types.intType();
                idxDecl->isVal = false;
                idxDecl->value = std::move(idxInit);
                blk->stmts.push_back(std::move(idxDecl));

                auto lenLit = std::make_unique<HirExpr>();
                lenLit->kind = HirExpr::Kind::IntLit;
                lenLit->loc = av.loc;
                lenLit->type = m_types.intType();
                lenLit->rawIntBits = spInfo.arrayLen;

                auto cond = std::make_unique<HirExpr>();
                cond->kind = HirExpr::Kind::Binary;
                cond->loc = av.loc;
                cond->binaryOp = HirBinaryOp::Lt;
                cond->type = m_types.booleanType();
                auto iRef1 = std::make_unique<HirExpr>();
                iRef1->kind = HirExpr::Kind::LocalRef;
                iRef1->loc = av.loc;
                iRef1->symbolId = idxLocal;
                iRef1->type = m_types.intType();
                cond->lhs = std::move(iRef1);
                cond->rhs = std::move(lenLit);

                auto loopBody = std::make_unique<HirExpr>();
                loopBody->kind = HirExpr::Kind::Block;
                loopBody->loc = av.loc;
                loopBody->type = m_types.unitType();

                auto spRef2 = std::make_unique<HirExpr>();
                spRef2->kind = HirExpr::Kind::LocalRef;
                spRef2->loc = av.loc;
                spRef2->symbolId = spLocal;
                spRef2->type = spType;
                auto iRef2 = std::make_unique<HirExpr>();
                iRef2->kind = HirExpr::Kind::LocalRef;
                iRef2->loc = av.loc;
                iRef2->symbolId = idxLocal;
                iRef2->type = m_types.intType();
                auto arrGet = std::make_unique<HirExpr>();
                arrGet->kind = HirExpr::Kind::IndexAccess;
                arrGet->loc = av.loc;
                arrGet->type = spInfo.elemType;
                arrGet->object = std::move(spRef2);
                arrGet->indexExpr = std::move(iRef2);

                auto addCall = std::make_unique<HirExpr>();
                addCall->kind = HirExpr::Kind::MethodCall;
                addCall->loc = av.loc;
                addCall->symbolId = addFuncId;
                addCall->type = m_funcSigs[addFuncId].returnType;
                auto lref = std::make_unique<HirExpr>();
                lref->kind = HirExpr::Kind::LocalRef;
                lref->loc = av.loc;
                lref->symbolId = listLocalId;
                lref->type = arrListTid;
                addCall->object = std::move(lref);
                auto coercedElem = coerceExprToType(std::move(arrGet), addParamType, av.loc, nullptr);
                addCall->callArgs.push_back(HirCallArgInit{1u, wrapUncheckedRefCastIfNeeded(std::move(coercedElem), addParamType)});
                auto addSt = std::make_unique<HirStmt>();
                addSt->kind = HirStmt::Kind::Expr;
                addSt->loc = av.loc;
                addSt->expr = std::move(addCall);
                loopBody->stmts.push_back(std::move(addSt));

                auto incAssign = std::make_unique<HirStmt>();
                incAssign->kind = HirStmt::Kind::Assign;
                incAssign->loc = av.loc;
                incAssign->assignOp = AssignOp::Assign;
                incAssign->lvalue.rootKind = HirLValue::RootKind::Local;
                incAssign->lvalue.rootId = idxLocal;
                incAssign->lvalue.rootType = m_types.intType();
                auto addOne = std::make_unique<HirExpr>();
                addOne->kind = HirExpr::Kind::Binary;
                addOne->loc = av.loc;
                addOne->binaryOp = HirBinaryOp::Add;
                addOne->type = m_types.intType();
                auto iRef3 = std::make_unique<HirExpr>();
                iRef3->kind = HirExpr::Kind::LocalRef;
                iRef3->loc = av.loc;
                iRef3->symbolId = idxLocal;
                iRef3->type = m_types.intType();
                auto oneLit = std::make_unique<HirExpr>();
                oneLit->kind = HirExpr::Kind::IntLit;
                oneLit->loc = av.loc;
                oneLit->type = m_types.intType();
                oneLit->rawIntBits = 1;
                addOne->lhs = std::move(iRef3);
                addOne->rhs = std::move(oneLit);
                incAssign->value = std::move(addOne);
                loopBody->stmts.push_back(std::move(incAssign));

                auto whileSt = std::make_unique<HirStmt>();
                whileSt->kind = HirStmt::Kind::While;
                whileSt->loc = av.loc;
                whileSt->loopId = nextLoopId();
                whileSt->cond = std::move(cond);
                whileSt->body = std::move(loopBody);
                blk->stmts.push_back(std::move(whileSt));
                continue;
            }

            // 分支 2：List<T> 快速下标循环展开
            if (m_types.isValid(retType) && m_types.isSubtype(spType, retType)) {
                uint32_t spLocal = allocLocalId();
                auto spDecl = std::make_unique<HirStmt>();
                spDecl->kind = HirStmt::Kind::VarDecl;
                spDecl->loc = av.loc;
                spDecl->varId = spLocal;
                spDecl->varName = "__spread_src";
                spDecl->varType = spType;
                spDecl->isVal = true;
                spDecl->value = std::move(spreadHir);
                blk->stmts.push_back(std::move(spDecl));

                uint32_t idxLocal = allocLocalId();
                auto idxInit = std::make_unique<HirExpr>();
                idxInit->kind = HirExpr::Kind::IntLit;
                idxInit->loc = av.loc;
                idxInit->type = m_types.intType();
                idxInit->rawIntBits = 0;
                auto idxDecl = std::make_unique<HirStmt>();
                idxDecl->kind = HirStmt::Kind::VarDecl;
                idxDecl->loc = av.loc;
                idxDecl->varId = idxLocal;
                idxDecl->varName = "__spread_i";
                idxDecl->varType = m_types.intType();
                idxDecl->isVal = false;
                idxDecl->value = std::move(idxInit);
                blk->stmts.push_back(std::move(idxDecl));

                auto spRefForSize = std::make_unique<HirExpr>();
                spRefForSize->kind = HirExpr::Kind::LocalRef;
                spRefForSize->loc = av.loc;
                spRefForSize->symbolId = spLocal;
                spRefForSize->type = spType;
                auto sizeExpr = checkMemberAccessOnExpr(av.loc, "size", std::move(spRefForSize));

                auto cond = std::make_unique<HirExpr>();
                cond->kind = HirExpr::Kind::Binary;
                cond->loc = av.loc;
                cond->binaryOp = HirBinaryOp::Lt;
                cond->type = m_types.booleanType();
                auto iRef1 = std::make_unique<HirExpr>();
                iRef1->kind = HirExpr::Kind::LocalRef;
                iRef1->loc = av.loc;
                iRef1->symbolId = idxLocal;
                iRef1->type = m_types.intType();
                cond->lhs = std::move(iRef1);
                cond->rhs = std::move(sizeExpr);

                auto loopBody = std::make_unique<HirExpr>();
                loopBody->kind = HirExpr::Kind::Block;
                loopBody->loc = av.loc;
                loopBody->type = m_types.unitType();

                auto getOp = lookupOperatorMethod(spType, "get", {m_types.intType()}, false);
                if (getOp.found) {
                    auto spRef2 = std::make_unique<HirExpr>();
                    spRef2->kind = HirExpr::Kind::LocalRef;
                    spRef2->loc = av.loc;
                    spRef2->symbolId = spLocal;
                    spRef2->type = spType;
                    auto iRef2 = std::make_unique<HirExpr>();
                    iRef2->kind = HirExpr::Kind::LocalRef;
                    iRef2->loc = av.loc;
                    iRef2->symbolId = idxLocal;
                    iRef2->type = m_types.intType();
                    auto getCall = std::make_unique<HirExpr>();
                    getCall->loc = av.loc;
                    getCall->type = elemType;
                    if (getOp.isVirtual) {
                        getCall->kind = HirExpr::Kind::VirtualCall;
                        getCall->vcallIfaceHash = getOp.ifaceHash;
                        getCall->vcallSlotIdx = getOp.slotIdx;
                        getCall->object = std::move(spRef2);
                        getCall->callArgs.push_back(HirCallArgInit{0u, std::move(iRef2)});
                    } else {
                        getCall->kind = HirExpr::Kind::MethodCall;
                        getCall->symbolId = getOp.funcId;
                        getCall->object = std::move(spRef2);
                        getCall->callArgs.push_back(HirCallArgInit{1u, std::move(iRef2)});
                    }
                    auto addCall = std::make_unique<HirExpr>();
                    addCall->kind = HirExpr::Kind::MethodCall;
                    addCall->loc = av.loc;
                    addCall->symbolId = addFuncId;
                    addCall->type = m_funcSigs[addFuncId].returnType;
                    auto lref = std::make_unique<HirExpr>();
                    lref->kind = HirExpr::Kind::LocalRef;
                    lref->loc = av.loc;
                    lref->symbolId = listLocalId;
                    lref->type = arrListTid;
                    addCall->object = std::move(lref);
                    auto wrappedElem = wrapUncheckedRefCastIfNeeded(std::move(getCall), addParamType);
                    addCall->callArgs.push_back(HirCallArgInit{1u, std::move(wrappedElem)});
                    auto addSt = std::make_unique<HirStmt>();
                    addSt->kind = HirStmt::Kind::Expr;
                    addSt->loc = av.loc;
                    addSt->expr = std::move(addCall);
                    loopBody->stmts.push_back(std::move(addSt));
                }

                auto incAssign = std::make_unique<HirStmt>();
                incAssign->kind = HirStmt::Kind::Assign;
                incAssign->loc = av.loc;
                incAssign->assignOp = AssignOp::Assign;
                incAssign->lvalue.rootKind = HirLValue::RootKind::Local;
                incAssign->lvalue.rootId = idxLocal;
                incAssign->lvalue.rootType = m_types.intType();
                auto addOne = std::make_unique<HirExpr>();
                addOne->kind = HirExpr::Kind::Binary;
                addOne->loc = av.loc;
                addOne->binaryOp = HirBinaryOp::Add;
                addOne->type = m_types.intType();
                auto iRef3 = std::make_unique<HirExpr>();
                iRef3->kind = HirExpr::Kind::LocalRef;
                iRef3->loc = av.loc;
                iRef3->symbolId = idxLocal;
                iRef3->type = m_types.intType();
                auto oneLit = std::make_unique<HirExpr>();
                oneLit->kind = HirExpr::Kind::IntLit;
                oneLit->loc = av.loc;
                oneLit->type = m_types.intType();
                oneLit->rawIntBits = 1;
                addOne->lhs = std::move(iRef3);
                addOne->rhs = std::move(oneLit);
                incAssign->value = std::move(addOne);
                loopBody->stmts.push_back(std::move(incAssign));

                auto whileSt = std::make_unique<HirStmt>();
                whileSt->kind = HirStmt::Kind::While;
                whileSt->loc = av.loc;
                whileSt->loopId = nextLoopId();
                whileSt->cond = std::move(cond);
                whileSt->body = std::move(loopBody);
                blk->stmts.push_back(std::move(whileSt));
                continue;
            }

            // 分支 3：通用结构化可迭代对象（Set<T> / Range / 自定义 operator fun iterator/hasNext/next）
            auto iterOp = lookupOperatorMethod(spType, "iterator", {}, false);
            if (iterOp.found && m_types.isValid(iterOp.returnType)) {
                TypeId itType = iterOp.returnType;
                auto hasNextOp = lookupOperatorMethod(itType, "hasNext", {}, false);
                auto nextOp = lookupOperatorMethod(itType, "next", {}, true);
                if (hasNextOp.found && hasNextOp.returnType == m_types.booleanType() && nextOp.found && (!m_types.isValid(elemType) || m_types.isSubtype(nextOp.returnType, elemType))) {
                    auto iterCall = std::make_unique<HirExpr>();
                    iterCall->loc = av.loc;
                    iterCall->type = itType;
                    if (iterOp.isVirtual) {
                        iterCall->kind = HirExpr::Kind::VirtualCall;
                        iterCall->vcallIfaceHash = iterOp.ifaceHash;
                        iterCall->vcallSlotIdx = iterOp.slotIdx;
                        iterCall->object = std::move(spreadHir);
                    } else if (iterOp.isMemberExt) {
                        iterCall->kind = HirExpr::Kind::Call;
                        iterCall->symbolId = iterOp.funcId;
                        iterCall->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[iterOp.dispatchThisIdx], av.loc)});
                        iterCall->callArgs.push_back(HirCallArgInit{1u, std::move(spreadHir)});
                    } else {
                        iterCall->kind = HirExpr::Kind::MethodCall;
                        iterCall->symbolId = iterOp.funcId;
                        iterCall->object = std::move(spreadHir);
                    }

                    uint32_t itLocal = allocLocalId();
                    auto itDecl = std::make_unique<HirStmt>();
                    itDecl->kind = HirStmt::Kind::VarDecl;
                    itDecl->loc = av.loc;
                    itDecl->varId = itLocal;
                    itDecl->varName = "__spread_it";
                    itDecl->varType = itType;
                    itDecl->isVal = !nextOp.isMutating;
                    itDecl->value = std::move(iterCall);
                    blk->stmts.push_back(std::move(itDecl));

                    auto makeItRef = [&]() {
                        auto r = std::make_unique<HirExpr>();
                        r->kind = HirExpr::Kind::LocalRef;
                        r->loc = av.loc;
                        r->symbolId = itLocal;
                        r->type = itType;
                        return r;
                    };

                    auto cond = std::make_unique<HirExpr>();
                    cond->loc = av.loc;
                    cond->type = m_types.booleanType();
                    if (hasNextOp.isVirtual) {
                        cond->kind = HirExpr::Kind::VirtualCall;
                        cond->vcallIfaceHash = hasNextOp.ifaceHash;
                        cond->vcallSlotIdx = hasNextOp.slotIdx;
                        cond->object = makeItRef();
                    } else {
                        cond->kind = HirExpr::Kind::MethodCall;
                        cond->symbolId = hasNextOp.funcId;
                        cond->object = makeItRef();
                    }

                    auto nextCall = std::make_unique<HirExpr>();
                    nextCall->loc = av.loc;
                    nextCall->type = nextOp.returnType;
                    if (nextOp.isVirtual) {
                        nextCall->kind = HirExpr::Kind::VirtualCall;
                        nextCall->vcallIfaceHash = nextOp.ifaceHash;
                        nextCall->vcallSlotIdx = nextOp.slotIdx;
                        nextCall->object = makeItRef();
                    } else {
                        nextCall->kind = HirExpr::Kind::MethodCall;
                        nextCall->symbolId = nextOp.funcId;
                        nextCall->object = makeItRef();
                        if (nextOp.isMutating) {
                            nextCall->isMutatingCall = true;
                            nextCall->mutatingLValue.rootKind = HirLValue::RootKind::Local;
                            nextCall->mutatingLValue.rootId = itLocal;
                            nextCall->mutatingLValue.rootType = itType;
                        }
                    }

                    auto loopBody = std::make_unique<HirExpr>();
                    loopBody->kind = HirExpr::Kind::Block;
                    loopBody->loc = av.loc;
                    loopBody->type = m_types.unitType();

                    auto addCall = std::make_unique<HirExpr>();
                    addCall->kind = HirExpr::Kind::MethodCall;
                    addCall->loc = av.loc;
                    addCall->symbolId = addFuncId;
                    addCall->type = m_funcSigs[addFuncId].returnType;
                    auto lref = std::make_unique<HirExpr>();
                    lref->kind = HirExpr::Kind::LocalRef;
                    lref->loc = av.loc;
                    lref->symbolId = listLocalId;
                    lref->type = arrListTid;
                    addCall->object = std::move(lref);
                    auto coercedElem = coerceExprToType(std::move(nextCall), addParamType, av.loc, nullptr);
                    addCall->callArgs.push_back(HirCallArgInit{1u, wrapUncheckedRefCastIfNeeded(std::move(coercedElem), addParamType)});
                    auto addSt = std::make_unique<HirStmt>();
                    addSt->kind = HirStmt::Kind::Expr;
                    addSt->loc = av.loc;
                    addSt->expr = std::move(addCall);
                    loopBody->stmts.push_back(std::move(addSt));

                    auto whileSt = std::make_unique<HirStmt>();
                    whileSt->kind = HirStmt::Kind::While;
                    whileSt->loc = av.loc;
                    whileSt->loopId = nextLoopId();
                    whileSt->cond = std::move(cond);
                    whileSt->body = std::move(loopBody);
                    blk->stmts.push_back(std::move(whileSt));
                    continue;
                }
            }

            diagError(m_currentFile, av.loc, "spread operand of type '" + m_types.nameOf(spType) + "' is not an iterable or InlineArray of '" + m_types.nameOf(elemType) + "'");
            continue;
        } else {
            auto argHir = checkExpr(*av.value, elemType, false);
            if (m_types.isValid(elemType) && m_types.isValid(argHir->type) && !m_types.isSubtype(argHir->type, elemType) && argHir->type != m_types.nothingType()) {
                diagError(m_currentFile, av.loc, "vararg element type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(argHir->type) + "'");
            }
            makeAddStmt(std::move(argHir), av.loc);
        }
    }

    auto tailRef = std::make_unique<HirExpr>();
    tailRef->kind = HirExpr::Kind::LocalRef;
    tailRef->loc = callLoc;
    tailRef->symbolId = listLocalId;
    tailRef->type = arrListTid;
    blk->tailExpr = wrapUncheckedRefCastIfNeeded(std::move(tailRef), retType);
    return blk;
}

} // namespace yk
