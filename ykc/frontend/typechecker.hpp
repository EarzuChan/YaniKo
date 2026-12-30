#pragma once

#include "common/diagnostic.hpp"
#include "frontend/ast.hpp"
#include "frontend/hir.hpp"
#include "frontend/hir_logical.hpp"

#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yk {

struct ModuleFileInput {
    std::string moduleName;
    std::string filePath;
    bool isDep = false;
    bool isApiDep = true;
    const AstModule* ast = nullptr;
};

// 内部变换仅描述一次声明级编辑，不向调用方暴露可变实例。
struct TemplateEdit {
    SourceLoc target;
    std::shared_ptr<const HirExpr> replacement;
};
using TemplateTransform = std::function<std::vector<TemplateEdit>(const HirTemplate&, const HirFunction&, const HirModule&)>;
struct HirTimings {
    double proofMs = 0;
    double templateMs = 0;
    double comparisonMs = 0;
    double inlineMs = 0;
    double verifyMs = 0;
    double contractMs = 0;
    double sharedMs = 0;
    double symbolicMs = 0;
    double fingerprintMs = 0;
};

// 检查实参所需的符号环境，均已换算到调用方环境
struct CallArgSyms {
    std::vector<SymTypeId> params; // 下标与具体形参类型一致；缺失时只按具体类型判定
    std::unordered_map<std::string, SymTypeId> typeParams; // 默认实参按名引用的被调声明形参
    bool openDecl = false; // 被调声明位于外层形参环境中，默认实参不可见的外层形参仍可能出现在其类型里
    bool suspendDefaults = false; // 无独立 FuncSig 的接口槽和局部声明为默认实参提供挂起上下文
    int32_t varargParamIndex = -1; // 与 params 一致，包含接收者
    TypeId varargElemType = INVALID_TYPE_ID;
};

class TypeChecker {
    friend struct YklibInterfaceExtractor;

public:
    TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag);
    ~TypeChecker();

    HirModule check(const AstModule& userAst);
    // 仅在本次检查的输入 AST 仍存活时重算。
    void finalizeModuleContractsAndImports(HirModule& mod);
    HirModule checkFiles(const std::vector<ModuleFileInput>& files, const TemplateTransform& transform = {}, HirTimings* timings = nullptr);
    HirModule checkPasses(const std::vector<ModuleFileInput>& files, std::span<const LogicalPass> passes, const LogicalPass& restore = {}, std::unique_ptr<TypeChecker>* outChecker = nullptr,
                          std::unique_ptr<LogicalProgram>* outProgram = nullptr);

    struct SharedGenericVerifyProbe {
        std::string moduleName;
        std::string templateKey;
        std::string exportSymbolKey;
        std::vector<std::string> logicalTypeArgs;
        uint64_t expectedSigHash = 0;
        std::string targetFile;
        uint32_t targetOffset = 0;
        std::string targetName;
        bool isTypeTemplate = false;
    };
    void setSharedGenericVerifyProbes(std::vector<SharedGenericVerifyProbe> probes) {
        m_sharedVerifyProbes = std::move(probes);
    }

private:
    struct LocalBinding {
        uint32_t id = 0;
        bool isParam = false;
        bool isVal = true;
        bool isLateinit = false;
        TypeId type = INVALID_TYPE_ID;
        bool isLocalFuncCapture = false;
        bool isBoxed = false;
        bool readOnlyCapture = false;
        uint32_t boxLocalId = INVALID_LIR_ID;
        TypeId boxClassType = INVALID_TYPE_ID;
        bool isDelegated = false;
        uint32_t delegateLocalId = INVALID_LIR_ID;
        TypeId delegateType = INVALID_TYPE_ID;
        uint32_t delegateGetFuncId = INVALID_LIR_ID;
        uint32_t delegateSetFuncId = INVALID_LIR_ID;
        bool delegateSetMutating = false;
        uint32_t boxGetFuncId = INVALID_LIR_ID;
        uint32_t boxSetFuncId = INVALID_LIR_ID;
        bool isInlinedFuncParam = false;
        bool isCrossinlineFuncParam = false;
        SymTypeId symType = INVALID_SYM_TYPE_ID;
        SymTypeId delegateSymType = INVALID_SYM_TYPE_ID;
        std::string scopePath;
        std::string declCountKey;
    };

    struct CaptureOrigin {
        enum class Kind : uint8_t {
            Local,
            This
        };
        Kind kind = Kind::Local;
        size_t originScopeIdx = 0;
        std::string varName;
        std::string scopePath;
        std::string declCountKey;
        uint32_t storageId = 0;
        bool storageIsParam = false;
        TypeId storageType = INVALID_TYPE_ID;
        TypeId semanticType = INVALID_TYPE_ID;
        SymTypeId symStorageType = INVALID_SYM_TYPE_ID;
        SymTypeId symSemanticType = INVALID_SYM_TYPE_ID;
        bool isBoxed = false;
        bool isLateinit = false;
        bool isThisClass = false;
        bool isThisMutating = false;
        uint32_t shadowRank = 0;

        uint64_t key() const {
            return ((kind == Kind::This ? 1ULL : 0ULL) << 63u) | (static_cast<uint64_t>(originScopeIdx) << 32u) | static_cast<uint64_t>(storageId);
        }
    };

    struct ConstVal {
        enum class Kind : uint8_t {
            None = 0,
            Int,
            Float,
            Bool,
            Char,
            String
        };
        Kind kind = Kind::None;
        TypeId type = INVALID_TYPE_ID;
        uint64_t intBits = 0;
        double floatVal = 0.0;
        bool boolVal = false;
        uint32_t charVal = 0;
        std::string strVal;
        std::vector<std::string> embeddedModules;
    };

    struct GlobalInfo {
        uint32_t id = INVALID_LIR_ID;
        bool isVal = true;
        bool isConst = false;
        bool hasConstVal = false;
        ConstVal constVal;
        std::string constContractKey;
        const AstGlobalVarDecl* astDecl = nullptr;
        std::string sourceFile;
        bool isLateinit = false;
        bool isNative = false;
        std::string nativeName;
        AstVisibility visibility = AstVisibility::Internal;
        bool isPublishedApi = false;
        TypeId type = INVALID_TYPE_ID;
        bool initialized = false;
        bool checking = false;
        bool checked = false;
        SourceLoc loc;
        bool isDelegated = false;
        TypeId delegateType = INVALID_TYPE_ID;
        uint32_t getterFuncId = INVALID_LIR_ID;
        uint32_t setterFuncId = INVALID_LIR_ID;
        uint32_t hostGetterFuncId = INVALID_LIR_ID;
        uint32_t hostSetterFuncId = INVALID_LIR_ID;
        bool setterIsMutating = false;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
        uint32_t depGlobalGetFuncId = INVALID_LIR_ID;
        uint32_t depGlobalSetFuncId = INVALID_LIR_ID;
    };

    struct EnumVariantMeta {
        uint32_t ordinal = 0;
        std::string name;
        bool hasPayload = false;
        SourceLoc loc;
        std::vector<std::string> fieldNames;
        std::vector<TypeId> fieldTypes;
        std::vector<uint32_t> variantFieldIndices;
        std::vector<uint32_t> physicalFieldIndices;
    };

    struct SmartCastKey {
        enum class RootKind : uint8_t {
            Local,
            Global,
            This
        };
        RootKind rootKind = RootKind::Local;
        uint32_t rootId = 0;
        std::vector<uint32_t> fieldChain;

        bool operator==(const SmartCastKey& other) const {
            return rootKind == other.rootKind && rootId == other.rootId && fieldChain == other.fieldChain;
        }
    };

    struct SmartCastFact {
        TypeId narrowedType = INVALID_TYPE_ID;
        SymTypeId narrowedSym = INVALID_SYM_TYPE_ID; // 结论的来源；可独立于类型存在，此时本实例的类型未变而来源仍须更新
        bool isNullKnown = false;
        int32_t enumVariantOrdinal = -1;
    };

    struct SmartCastEnv {
        std::vector<std::pair<SmartCastKey, SmartCastFact>> entries;

        const SmartCastFact* find(const SmartCastKey& key) const {
            for (const auto& entry : entries) {
                if (entry.first == key) {
                    return &entry.second;
                }
            }
            return nullptr;
        }

        void set(const SmartCastKey& key, const SmartCastFact& fact) {
            for (auto& entry : entries) {
                if (entry.first == key) {
                    entry.second = fact;
                    return;
                }
            }
            entries.push_back({key, fact});
        }

        void invalidateRoot(SmartCastKey::RootKind rootKind, uint32_t rootId) {
            for (size_t i = 0; i < entries.size();) {
                if (entries[i].first.rootKind == rootKind && entries[i].first.rootId == rootId) {
                    entries.erase(entries.begin() + static_cast<ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
        }
    };

    struct ConditionFacts {
        SmartCastEnv whenTrue;
        SmartCastEnv whenFalse;
        bool computed = false;
    };

    bool checkNoValueCycles(TypeId startId, SourceLoc errLoc, std::vector<TypeId>& stack);
    TypeId commonBranchType(TypeId a, TypeId b);
    void collectSealedDeclarations();
    std::vector<std::pair<std::string, const AstTypeDecl*>> localSupertypes() const;
    void resolveSealedHierarchy();
    bool checkStaticTypeRelation(TypeId lhs, TypeId rhs, int32_t enumVariantOrdinal = -1) const;
    bool isTypeSubtypeOfOrEqual(TypeId sub, TypeId sup) const;
    bool isNullableSafeOpTarget(TypeId t) const;
    ConditionFacts extractConditionFacts(const HirExpr* cond, const SmartCastEnv& baseEnv);
    void applyFactToEnv(SmartCastEnv& env, const SmartCastKey& key, const SmartCastFact& fact);
    std::unique_ptr<HirExpr> wrapWithSmartCastIfNeeded(std::unique_ptr<HirExpr> expr, const SmartCastEnv& env, int32_t* outVariantOrdinal = nullptr);
    void invalidateLoopWrites(const AstStmt& loop, bool conditionOnly = false);
    void invalidateDeferWrites(SmartCastEnv& env, size_t first) const;
    bool tryBuildSmartCastKey(const HirExpr* expr, SmartCastKey& outKey, bool& outIsMutableRoot) const;
    std::unique_ptr<HirExpr> coerceExprToType(std::unique_ptr<HirExpr> expr, TypeId targetType, SourceLoc loc, const char* contextMsg);
    bool resolveTypeOrEnumVariant(const AstTypeName& tn, TypeId subjectType, const std::string& file, TypeId& outType, int32_t& outVariantOrd, bool& outResolvedAsVariant);
    bool isSealedSubtreeCovered(TypeId ifaceId, const std::unordered_map<TypeId, bool>& matchedTypes);
    SmartCastEnv intersectEnvs(const SmartCastEnv& a, const SmartCastEnv& b);
    std::unique_ptr<HirExpr> checkMemberAccessOnExpr(const SourceLoc& loc, const std::string& name, std::unique_ptr<HirExpr> objHir);
    enum class InvokeSource {
        None,
        Direct,
        Extension
    };
    InvokeSource invokeSource(TypeId type) const;
    bool hasInvokeCandidate(TypeId type) const {
        return invokeSource(type) != InvokeSource::None;
    }
    void checkInvokeOperator(const AstExpr& call, const AstExpr* receiver, const std::string& method, bool isOperator);
    std::unique_ptr<HirExpr> checkCallOnMemberExpr(const AstExpr& expr, std::unique_ptr<HirExpr> recv, const std::string& mName, const AstExpr* rawRecvAst, TypeId expectedType, bool hasFallback = false);

    struct AccessGrant {
        AstVisibility visibility = AstVisibility::Private;
        TypeId ownerType = INVALID_TYPE_ID;
        std::string ownerModule;
        uint32_t ownerFileId = 0;
        bool isPublishedApi = false;
    };

    // 统一访问契约：保留权限等级、声明归属与 @PublishedApi 的完整授权集合，消除多继承顺序与委托归属分叉
    struct AccessContract {
        std::vector<AccessGrant> grants;

        bool empty() const {
            return grants.empty();
        }
        AstVisibility widestVisibility() const;
        bool anyPublishedInternal() const;
    };

    struct FuncSig {
        uint32_t id = 0;
        std::string name;
        std::string sourceFile;
        AstVisibility visibility = AstVisibility::Internal;
        bool isPrelude = false;
        bool isBuiltin = false;
        bool isTestEntry = false;
        bool isNative = false;
        std::string nativeName;
        bool isExternal = false;
        std::string externalDll;
        std::string externalSymbol;
        std::vector<ExternalParamMode> externalParamModes;
        bool isMutating = false;
        bool isOverride = false;
        bool isOperator = false;
        bool isInfix = false;
        bool isInline = false;
        bool isSuspend = false;
        bool isPublishedApi = false;
        std::vector<bool> paramIsNoinline;
        std::vector<bool> paramIsCrossinline;
        std::unordered_map<uint32_t, std::vector<TypeId>> paramInterfaceBounds;
        bool isStructMethod = false;
        bool isClassMethod = false;
        bool isExtension = false;
        bool isMemberExtension = false;
        TypeId receiverType = INVALID_TYPE_ID;
        bool isCtor = false;
        bool isSingletonInit = false;
        TypeId ownerStructType = INVALID_TYPE_ID;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<SymTypeId> paramSymTypes;
        std::vector<const AstExpr*> paramDefaults;
        std::unordered_map<std::string, TypeId> typeParamBindings;
        size_t captureTailCount = 0;
        TypeId returnType = INVALID_TYPE_ID;
        SymTypeId returnSymType = INVALID_SYM_TYPE_ID;
        SymTypeId ownerSymType = INVALID_SYM_TYPE_ID;
        bool returnTypeKnown = false;
        TypeId pendingOverrideReturn = INVALID_TYPE_ID;
        bool checking = false;
        SourceLoc loc;
        const AstFuncDecl* astDecl = nullptr;
        int32_t varargParamIndex = -1;
        TypeId varargElemType = INVALID_TYPE_ID;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
        std::string exportSymbolKey;
        uint64_t sigHash = 0;
        bool isSyntheticExportHelper = false;
        AccessContract access;
    };

    struct PropertyAccess {
        TypeId declaringInterface = INVALID_TYPE_ID;
        TypeId setterInterface = INVALID_TYPE_ID;
        std::string name;
        SourceLoc loc;
        AstVisibility visibility = AstVisibility::Internal;
        AstVisibility setterVisibility = AstVisibility::Internal;
        bool isPublishedApi = false;
        bool setterPublishedApi = false;
        bool isVal = true;
        AccessContract getterAccess;
        AccessContract setterAccess;
    };

    struct InterfacePropView : PropertyAccess {
        TypeId type = INVALID_TYPE_ID;
        SymTypeId symType = INVALID_SYM_TYPE_ID;
        TypeId getDispatchIface = INVALID_TYPE_ID;
        uint32_t getDispatchSlot = INVALID_LIR_ID;
        TypeId setDispatchIface = INVALID_TYPE_ID;
        uint32_t setDispatchSlot = INVALID_LIR_ID;
    };

    struct PropMeta : PropertyAccess {
        bool isConst = false;
        bool hasConstVal = false;
        bool constChecking = false;
        ConstVal constVal;
        std::string constContractKey;
        bool isOverride = false;
        bool hasBackingField = true;
        bool isLateinit = false;
        uint32_t physicalFieldIndex = INVALID_LIR_ID;
        TypeId type = INVALID_TYPE_ID;
        SymTypeId symType = INVALID_SYM_TYPE_ID;
        bool hasCustomGetter = false;
        bool hasCustomSetter = false;
        uint32_t getterFuncId = INVALID_LIR_ID;
        uint32_t setterFuncId = INVALID_LIR_ID;
        uint32_t hostGetterFuncId = INVALID_LIR_ID;
        uint32_t hostSetterFuncId = INVALID_LIR_ID;
        const AstStructFieldDecl* astField = nullptr;
        uint32_t slotIdxGet = 0;
        uint32_t slotIdxSet = 0;
        bool hasDefaultGetter = false;
        bool hasDefaultSetter = false;
        uint32_t defaultGetterFuncId = INVALID_LIR_ID;
        uint32_t defaultSetterFuncId = INVALID_LIR_ID;
        bool isDelegated = false;
        uint32_t delegateFieldIndex = INVALID_LIR_ID;
        TypeId delegateType = INVALID_TYPE_ID;
        uint32_t delegateGetFuncId = INVALID_LIR_ID;
        uint32_t delegateSetFuncId = INVALID_LIR_ID;
        bool delegateSetMutating = false;
    };

    struct ExtensionPropMeta : PropertyAccess {
        std::string sourceFile;
        TypeId ownerStructType = INVALID_TYPE_ID; // 非 INVALID 表示成员扩展属性
        TypeId receiverType = INVALID_TYPE_ID;
        TypeId propType = INVALID_TYPE_ID;
        uint32_t getterFuncId = INVALID_LIR_ID;
        uint32_t setterFuncId = INVALID_LIR_ID;
        uint32_t hostGetterFuncId = INVALID_LIR_ID;
        uint32_t hostSetterFuncId = INVALID_LIR_ID;
        const AstGlobalVarDecl* astGlobal = nullptr;
        const AstStructFieldDecl* astField = nullptr;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
    };

    struct GenericFuncTemplate {
        std::string name;
        std::string sourceFile;
        const AstFuncDecl* astDecl = nullptr;
        bool isExtension = false;
        TypeId ownerStructType = INVALID_TYPE_ID;
        std::vector<bool> paramNeedsRuntimeType;
        std::vector<bool> paramNeedsWitness;
        bool isPublishedApi = false;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
    };

    // 按源码形参位置记录，接收者不占位。只有存在默认值的方法才分配
    using ArgumentDefaults = std::vector<HirInterfaceMethod>;

    struct StructMeta {
        TypeId typeId = INVALID_TYPE_ID;
        const AstTypeDecl* astDecl = nullptr;
        std::string sourceFile;
        AstTypeDeclKind declKind = AstTypeDeclKind::Struct;
        AstVisibility visibility = AstVisibility::Internal;
        bool isPublishedApi = false;
        bool isData = false;
        bool hasPrimaryCtor = false;
        bool isSingleton = false;
        bool isNoParentAnonymous = false;
        bool resolved = false;
        uint32_t singletonId = INVALID_LIR_ID;
        uint32_t singletonInitFuncId = INVALID_LIR_ID;
        TypeId companionTypeId = INVALID_TYPE_ID;
        TypeId outerTypeId = INVALID_TYPE_ID;
        uint32_t primaryCtorFuncId = INVALID_LIR_ID;
        std::vector<uint32_t> secondaryCtorFuncIds;
        std::unordered_map<std::string, uint32_t> fieldIndexByName;
        std::unordered_map<std::string, PropMeta> props;
        std::vector<std::string> propOrder;
        std::unordered_map<std::string, std::vector<uint32_t>> methodOverloads;
        std::unordered_map<std::string, std::vector<GenericFuncTemplate>> genericMethods;
        std::unordered_map<std::string, TypeId> nestedTypes;
        bool isEnum = false;
        std::vector<EnumVariantMeta> enumVariants;
        std::unordered_map<std::string, uint32_t> enumVariantByName;
        uint32_t equalsFuncId = INVALID_LIR_ID;
        uint32_t anyEqualsFuncId = INVALID_LIR_ID;
        uint32_t hashCodeFuncId = INVALID_LIR_ID;
        uint32_t toStringFuncId = INVALID_LIR_ID;
        std::vector<uint32_t> componentFuncIds;
        size_t primaryParamCount = 0;
        std::vector<bool> primaryParamIsField;
        std::vector<HirCapture> captures;
        std::vector<CaptureOrigin> captureOrigins;
        SymDeclScope enclosingSymScope; // 局部类型声明处的形参环境，捕获来源以它书写
        struct ClassDelegateInfo {
            TypeId ifaceType = INVALID_TYPE_ID;
            SymTypeId ifaceSym = INVALID_SYM_TYPE_ID;
            const AstExpr* expr = nullptr;
            uint32_t fieldIndex = INVALID_LIR_ID;
            SourceLoc loc;
        };
        std::vector<ClassDelegateInfo> classDelegates;
        std::vector<TypeId> dslMarkers;
        std::unordered_map<std::string, std::vector<uint32_t>> memberExtFuncs;
        std::unordered_map<std::string, std::vector<ExtensionPropMeta>> memberExtProps;
        // 泛型共享视图：记录逻辑字段类型与逻辑方法返回类型，物理实现指向 canonicalTypeId
        std::unordered_map<std::string, TypeId> logicalFieldTypes;

        // 属性读取、写入和调用均按接收者视图判型，不能用共享存储的 AnyRef 推断调用能力
        TypeId logicalFieldType(const std::string& name, TypeId storage) const {
            auto it = logicalFieldTypes.find(name);
            return it == logicalFieldTypes.end() || it->second == INVALID_TYPE_ID ? storage : it->second;
        }
        TypeId propertyType(const std::string& name) const {
            auto it = props.find(name);
            return it == props.end() ? INVALID_TYPE_ID : logicalFieldType(name, it->second.type);
        }

        // 执行目标仅在给定接收者视图内唯一，保留声明接口与该声明中的槽
        struct MemberOrigin {
            TypeId iface;
            uint32_t slot;
            bool isOperator = false;
        };
        std::unordered_map<uint32_t, MemberOrigin> inheritedMembers;
        std::unordered_map<uint32_t, ArgumentDefaults> methodDefaults;

        // 同一个默认方法可供多种接收者复用。合并其他接口带来的资格只属于当前接收者
        bool isOperatorMethod(uint32_t id, const FuncSig& sig) const {
            if (sig.isOperator || inheritedMembers.empty())
                return sig.isOperator;
            auto it = inheritedMembers.find(id);
            return it != inheritedMembers.end() && it->second.isOperator;
        }
        std::unordered_map<uint32_t, TypeId> logicalMethodRetTypes;
        std::unordered_map<uint32_t, std::vector<TypeId>> logicalMethodParamTypes;
        std::unordered_map<uint32_t, std::vector<TypeId>> logicalEnumVariantFieldTypes;
        std::unordered_map<std::string, TypeId> typeParamBindings;
        std::vector<SymTypeId> fieldSymTypes;
        std::vector<std::vector<SymTypeId>> enumVariantFieldSymTypes;
        std::vector<TypeId> directInterfaces;
        std::vector<SymTypeId> superIfaceSymTypes;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
        uint32_t depSingletonGetFuncId = INVALID_LIR_ID;
    };

    struct InterfaceMethodSig {
        std::string name;
        SourceLoc loc;
        TypeId declaringInterface = INVALID_TYPE_ID;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<const AstExpr*> paramDefaults;
        int32_t varargParamIndex = -1; // 接口签名不含 this
        TypeId varargElemType = INVALID_TYPE_ID;
        TypeId returnType = INVALID_TYPE_ID;
        uint32_t slotIdx = 0;
        bool isOverride = false;
        bool isOperator = false;
        bool isInfix = false;
        bool isSuspend = false;
        bool hasDefault = false;
        uint32_t defaultFuncId = INVALID_LIR_ID;
        const AstFuncDecl* astDecl = nullptr;

        void applyVararg(auto& sig) const {
            if (varargParamIndex >= 0) {
                sig.varargParamIndex = varargParamIndex + 1;
                sig.varargElemType = varargElemType;
            }
        }

        bool matchesVararg(const auto& sig, int32_t prefix = 0) const {
            return varargParamIndex < 0 ? sig.varargParamIndex < 0 : sig.varargParamIndex == varargParamIndex + prefix && sig.varargElemType == varargElemType;
        }
    };

    struct AnnotationClassMeta {
        TypeId typeId = INVALID_TYPE_ID;
        std::string name;
        std::string sourceFile;
        bool isDslMarker = false;
        const AstTypeDecl* astDecl = nullptr;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<const AstExpr*> paramDefaults;
    };

    struct TypeAliasInfo {
        const AstTypeAliasDecl* decl = nullptr;
        std::string sourceFile;
        TypeId resolvedType = INVALID_TYPE_ID;
        bool resolved = false;
        bool resolving = false;
        bool isPublishedApi = false;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
    };

    struct GenericTypeTemplate {
        std::string name;
        std::string sourceFile;
        const AstTypeDecl* astDecl = nullptr;
        std::vector<bool> paramNeedsRuntimeType;
        bool isPublishedApi = false;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;

        std::string declMangle() const {
            std::string result = ownerNamespace.empty() ? name : ownerNamespace + "." + name;
            if (astDecl->visibility == AstVisibility::Private)
                result += "$f" + std::to_string(ownerFileId);
            return result;
        }
    };

    struct GenericTypeArgScope {
        std::unordered_map<std::string, TypeId> bindings;
    };
    GenericTypeArgScope interfaceTypeScope(TypeId id) const;

    struct SymTypeParamScope {
        SymDeclFrame frame;
        std::unordered_map<std::string, SymTypeId> bindings;
        std::unordered_map<std::string, TypeId> declBounds;
        std::unordered_map<std::string, std::string> declFiles;
        std::unordered_map<std::string, std::vector<const AstTypeName*>> declBoundAsts;
        std::unordered_map<std::string, bool> isOwnerParam;
        // 标记该形参在当前检查的物理实例中是否被擦除共享，以及未擦除特化时的固定具体类型
        std::unordered_map<std::string, bool> isErasedParam;
        std::unordered_map<std::string, TypeId> concreteBindings;
        bool hidesOuterParams = false; // 外层形参在此不可按名引用，但其绑定仍可能出现在具体类型中
    };

    // 换入另一声明的形参环境并在离开时恢复：被检查的声明看不到触发者的形参，其类型名也不会被触发者的同名形参捕获
    class SymEnvironment {
    public:
        SymEnvironment(TypeChecker& checker, std::vector<SymTypeParamScope> scopes, bool active)
            : m_checker(checker), m_scopes(std::exchange(checker.m_symTypeParamStack, std::move(scopes))), m_active(std::exchange(checker.m_symTypeActive, active)) {}
        ~SymEnvironment() {
            m_checker.m_symTypeParamStack = std::move(m_scopes);
            m_checker.m_symTypeActive = m_active;
        }
        SymEnvironment(const SymEnvironment&) = delete;
        SymEnvironment& operator=(const SymEnvironment&) = delete;

    private:
        TypeChecker& m_checker;
        std::vector<SymTypeParamScope> m_scopes;
        bool m_active;
    };

    // 一次调用的符号证据：被调声明以自身环境书写形参类型，接收者、实参与显式类型实参都属于调用方环境
    struct SymCallSite {
        const void* decl = nullptr; // 引入类型参数的被调声明：函数，或构造与枚举变体所属的类型
        const std::vector<AstTypeParam>* typeParams = nullptr;
        const std::vector<AstParam>* params = nullptr;
        const AstTypeName* receiverAst = nullptr;
        const AstTypeName* returnAst = nullptr;
        std::string declFile;
        const std::vector<AstTypeName>* explicitTypeArgs = nullptr;
        std::vector<TypeId> inferredTypeArgs; // 按具体类型推断的实参，只能补足与外层形参无关的位置
        std::vector<std::pair<uint32_t, SymTypeId>> preArgSyms; // 推断阶段预检所得的非 Lambda 实参，下标对应 params
        std::vector<std::pair<uint32_t, SymTypeId>> lambdaSyms; // 推断阶段试检所得的 Lambda 与函数引用实参，下标对应 params
        TypeId expectedType = INVALID_TYPE_ID; // 参与推断的期望类型及其符号来源
        SymTypeId expectedSym = INVALID_SYM_TYPE_ID;
        SymTypeId recvSym = INVALID_SYM_TYPE_ID;
        TypeId ownerCanon = INVALID_TYPE_ID; // 成员声明所属的规范类型；顶层与扩展函数为无效值
        std::vector<SymTypeId> paramSyms; // 被调声明环境中的形参类型，下标与具体形参类型一致
        uint32_t paramOffset = 0u; // params 之前的接收者槽数
        std::vector<SymTypeId> expectedTypeArgs; // 检查实参时可用的类型实参，由 prepareCallSite 求出
    };

    // 试配只检查限定引用的接收者，候选签名确定后再构造函数值
    struct ReferenceReceiver {
        TypeId type = INVALID_TYPE_ID;
        bool unbound = false;
    };
    enum class ArgumentCheck {
        Overload,
        OverloadWithFallback,
        Inference,
        InferenceWithReferences
    };
    struct PrecheckedArgs {
        std::vector<TypeId> types;
        std::vector<SymTypeId> syms;
        std::vector<bool> hadError;
        std::vector<ReferenceReceiver> receivers;
        ReferenceReceiver receiver(size_t i) const {
            return receivers.empty() ? ReferenceReceiver{} : receivers[i];
        }
    };

    // 表达式的期望类型在当前环境中的符号来源，只在检查该表达式期间有效
    class ExpectedSymScope {
    public:
        ExpectedSymScope(TypeChecker& checker, SymTypeId sym) : m_checker(checker), m_saved(std::exchange(checker.m_state.expectedSym, sym)) {}
        ~ExpectedSymScope() {
            m_checker.m_state.expectedSym = m_saved;
        }
        ExpectedSymScope(const ExpectedSymScope&) = delete;
        ExpectedSymScope& operator=(const ExpectedSymScope&) = delete;

    private:
        TypeChecker& m_checker;
        SymTypeId m_saved;
    };

    // 声明在自身的类型环境中检查，不继承触发者的实例绑定与实例标记，正式绑定事实因此与首次触发者和检查顺序无关
    // 局部声明保留外层环境；resetImports 表示声明自身的导入需求不随触发者被抑制
    class DeclarationScope {
    public:
        DeclarationScope(TypeChecker& checker, bool inheritOuter, bool instance, bool resetImports);
        ~DeclarationScope();
        DeclarationScope(const DeclarationScope&) = delete;
        DeclarationScope& operator=(const DeclarationScope&) = delete;

    private:
        TypeChecker& m_checker;
        std::vector<GenericTypeArgScope> m_types;
        std::vector<SymTypeParamScope> m_symTypes;
        bool m_symActive;
        bool m_instantiation;
        bool m_suppress;
    };

    struct PendingGenericTypeBody {
        TypeId typeId = INVALID_TYPE_ID;
        std::unordered_map<std::string, TypeId> typeParamBindings;
        std::unordered_map<std::string, TypeId> symDeclBounds;
        std::unordered_map<std::string, std::string> symDeclFiles;
        std::unordered_map<std::string, std::vector<const AstTypeName*>> symDeclBoundAsts;
    };

    struct PendingGenericFuncBody {
        uint32_t funcId = INVALID_LIR_ID;
        std::unordered_map<std::string, TypeId> typeParamBindings;
        std::unordered_map<std::string, TypeId> symDeclBounds;
        std::unordered_map<std::string, std::string> symDeclFiles;
        std::unordered_map<std::string, std::vector<const AstTypeName*>> symDeclBoundAsts;
    };

    struct OperatorMatch {
        bool found = false;
        bool isVirtual = false;
        bool isMemberExt = false;
        size_t dispatchThisIdx = 0;
        uint32_t funcId = INVALID_LIR_ID;
        uint64_t ifaceHash = 0;
        uint32_t slotIdx = 0;
        TypeId returnType = INVALID_TYPE_ID;
        bool isMutating = false;
        std::vector<TypeId> paramTypes;
        std::vector<std::string> paramNames;
        std::vector<const AstExpr*> paramDefaults;
    };

    struct InterfaceSlotSpec {
        enum class Kind : uint8_t {
            Method,
            PropGet,
            PropSet
        };
        Kind kind = Kind::Method;
        std::string name;
        TypeId declaringInterface = INVALID_TYPE_ID;
        std::vector<TypeId> paramTypes;
        TypeId returnType = INVALID_TYPE_ID;
        uint32_t slotIdx = 0;
        bool isSuspend = false;
        bool isOperator = false;
        bool hasDefault = false;
        uint32_t defaultFuncId = INVALID_LIR_ID;
        std::vector<uint32_t> inheritedDefaults;
        uint32_t declarationSlot = INVALID_LIR_ID;
        AccessContract access;
        ArgumentDefaults argumentDefaults;
    };

    struct InterfaceMeta {
        TypeId typeId = INVALID_TYPE_ID;
        const AstTypeDecl* astDecl = nullptr;
        std::string sourceFile;
        AstVisibility visibility = AstVisibility::Internal;
        bool isPublishedApi = false;
        bool isSealed = false;
        bool isFunInterface = false;
        bool supersResolved = false;
        bool resolving = false;
        bool resolved = false;
        TypeId companionTypeId = INVALID_TYPE_ID;
        TypeId outerTypeId = INVALID_TYPE_ID;
        std::vector<TypeId> directSupers;
        std::vector<TypeId> allSupers;
        std::vector<InterfaceMethodSig> abstractMethods;
        std::unordered_map<std::string, PropMeta> abstractProps;
        std::vector<std::string> propOrder;
        std::vector<InterfaceSlotSpec> slots;
        std::unordered_map<std::string, TypeId> nestedTypes;
        std::vector<TypeId> sealedImplementors;
        bool hasOpenSubInterface = false;
        bool hasHiddenSealedSubtype = false;
        std::vector<TypeId> directSubInterfaces;
        std::vector<TypeId> directImplementors;
        std::vector<TypeId> transitiveSealedImplementors;
        std::vector<TypeId> dslMarkers;
        std::unordered_map<std::string, TypeId> symDeclBounds;
        std::unordered_map<std::string, std::string> symDeclFiles;
        std::unordered_map<std::string, std::vector<const AstTypeName*>> symDeclBoundAsts;
        std::vector<SymTypeId> superIfaceSymTypes;
        std::vector<std::vector<SymTypeId>> slotParamSymTypes;
        std::vector<SymTypeId> slotRetSymTypes;
        std::string ownerModule;
        std::string ownerNamespace;
        uint32_t ownerFileId = 0;
        bool isDep = false;
    };

    struct LocalDefaultScope;
    struct LocalFuncInfo {
        uint32_t id = 0;
        std::string name;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<SymTypeId> paramSymTypes;
        std::vector<const AstExpr*> paramDefaults;
        int32_t varargParamIndex = -1;
        TypeId varargElemType = INVALID_TYPE_ID;
        TypeId returnType = INVALID_TYPE_ID;
        SymTypeId returnSymType = INVALID_SYM_TYPE_ID;
        bool returnTypeKnown = false;
        bool isChecking = false;
        size_t barrierScopeDepth = 0;
        uint32_t nextLocalId = 0;
        std::vector<HirCapture> captures;
        std::vector<CaptureOrigin> captureOrigins;
        std::unordered_map<uint64_t, uint32_t> outerKeyToCaptureId;
        HirFunction* hirFunc = nullptr;
        std::unique_ptr<LocalDefaultScope> defaultScope;
    };

    struct ActiveLocalFuncCtx {
        uint32_t localFuncId = 0;
        size_t barrierScopeDepth = 0;
    };

    struct ActiveLocalTypeCtx {
        TypeId typeId = INVALID_TYPE_ID;
        size_t barrierScopeDepth = 0;
        std::unordered_map<uint64_t, uint32_t> outerKeyToFieldIdx;
    };

    struct ActiveLambdaCapture {
        CaptureOrigin origin;
        uint32_t fieldIndex = 0;
        SourceLoc loc;
    };

    struct ActiveLambdaCtx {
        size_t barrierScopeDepth = 0;
        std::string label;
        bool hasExpectedReturn = false;
        TypeId expectedReturnType = INVALID_TYPE_ID;
        SymTypeId expectedReturnSymType = INVALID_SYM_TYPE_ID;
        std::vector<SymTypeId> paramSymTypes;
        bool isInlineLambda = false;
        bool isCrossinline = false;
        TypeId outerReturnType = INVALID_TYPE_ID;
        SymTypeId outerReturnSym = INVALID_SYM_TYPE_ID;
        uint32_t nextLocalId = 1;
        std::vector<ActiveLambdaCapture> captures;
        std::unordered_map<uint64_t, uint32_t> outerKeyToFieldIdx;
        std::vector<HirExpr*> labeledReturnExprs;
        std::vector<TypeId> labeledReturnTypes;
        std::vector<SymTypeId> returnValueSyms; // 由 return@label 给出的返回值来源，与尾表达式一并合并
        std::vector<HirExpr*> propagateExprs;
    };

    enum class CaptureBarrierKind : uint8_t {
        LocalFunc,
        LocalType,
        Lambda
    };

    struct CaptureBarrier {
        CaptureBarrierKind kind = CaptureBarrierKind::Lambda;
        size_t scopeDepth = 0;
        size_t ctxIndex = 0;
    };

    struct EnclosingThisCtx {
        TypeId structType = INVALID_TYPE_ID;
        size_t scopeIdx = 0;
        uint32_t localId = 0;
        bool isParam = true;
        bool isClass = false;
        bool isMutating = false;
        bool isCtorOrInit = false;
        std::string typeLabel;
        std::string funcLabel;
        bool isReceiverLambda = false;
        std::vector<TypeId> dslMarkers;
        SymTypeId symType = INVALID_SYM_TYPE_ID;
        std::string scopePath;
        std::string declCountKey;
    };

    struct SamWrapperInfo {
        TypeId ifaceType = INVALID_TYPE_ID;
        TypeId classType = INVALID_TYPE_ID;
        TypeId fnType = INVALID_TYPE_ID;
        uint32_t ctorFuncId = INVALID_LIR_ID;
        uint32_t methodFuncId = INVALID_LIR_ID;
    };

    struct AstCallArgView {
        SourceLoc loc;
        std::string name;
        bool isSpread = false;
        const AstExpr* value = nullptr;
        std::string implicitLabel;
        bool trailingLambda = false;

        size_t position(size_t index, size_t count) const {
            return trailingLambda && count ? count - 1u : index;
        }
        template <class NameAt> size_t parameter(size_t index, bool last, size_t count, size_t vararg, NameAt nameAt) const {
            if (!name.empty()) {
                for (size_t i = 0; i < count; ++i)
                    if (nameAt(i) == name)
                        return i;
                return count;
            }
            if (trailingLambda || vararg >= count)
                return position(index, count);
            // vararg 后唯一的函数形参也可由括号内最后一个 Lambda 或函数引用提供
            if (last && vararg + 2u == count && !isSpread && value && (value->kind == AstExpr::Kind::Lambda || value->kind == AstExpr::Kind::FuncRef))
                return count - 1u;
            return std::min(index, vararg);
        }
    };

    struct FileScope {
        uint32_t fileId = 0;
        std::string moduleName;
        std::string filePath;
        std::string namespaceName;
        bool isDep = false;
        bool isApiDep = true;
        std::unordered_map<std::string, std::pair<std::string, std::string>> exactImports; // alias -> (ns, symName)
        std::vector<std::string> wildcardImports;
    };

    struct LoopCtx {
        uint32_t loopId = 0;
        std::string label;
        bool checkingDoBody = false;
        bool hasBreak = false;
        uint32_t firstSkippedLocal = INVALID_LIR_ID;
        SmartCastEnv continueFacts{};
        size_t nestedDeferBase = 0;
    };

    using BodyRelation = std::pair<SymTypeId, SymTypeId>;
    struct BodyProof {
        std::vector<SymTypeParamScope> scope;
        std::vector<BodyRelation> local;
    };
    std::vector<BodyProof> m_bodyProofs;
    void finishBodyProof(HirFunction& fn);
    void propagateBodyProofs(HirModule& mod);

    struct FuncCheckState {
        SmartCastEnv smartCasts;
        uint32_t syntheticLocalNextId = 1000000u;
        std::vector<std::unordered_map<std::string, LocalBinding>> scopes;
        std::vector<std::unordered_map<std::string, std::vector<uint32_t>>> localFuncScopes;
        std::vector<std::unordered_map<std::string, TypeId>> localTypeScopes;
        uint32_t nextLocalId = 0;
        TypeId currentReturnType = INVALID_TYPE_ID;
        SymTypeId currentReturnSym = INVALID_SYM_TYPE_ID;
        SymTypeId expectedSym = INVALID_SYM_TYPE_ID;
        // 函数体内出现过是否生效随实例变化的收窄，此后具体类型即使不含形参也可能只属于部分实例
        bool hasInstanceNarrowing = false;
        // 当前函数/闭包/局部函数/构造器/访问器体内是否存在仅在具体实例下巧合成立、声明级无法证明的类型关系
        std::vector<BodyRelation> bodyRelations;
        TypeId currentStructType = INVALID_TYPE_ID;
        bool inClass = false;
        bool inStructMutating = false;
        bool inStructCtorOrInit = false;
        bool inAccessor = false;
        uint32_t activePropFieldIdx = INVALID_LIR_ID;
        TypeId activePropType = INVALID_TYPE_ID;
        SymTypeId activePropSymType = INVALID_SYM_TYPE_ID;
        bool activePropHasBackingField = false;
        uint32_t ctorSelfLocalId = INVALID_LIR_ID;
        bool inGlobalInit = false;
        bool inSuspend = false;
        bool inDeferBoundary = false;
        bool inPublicInline = false;
        bool forbidPrivateDeps = false;
        std::string privateDepContext;
        bool allowingInlineParamForward = false;
        std::unordered_map<uint32_t, std::vector<TypeId>> paramInterfaceBounds;
        std::unordered_map<std::string, uint32_t> currentFuncTypeParams;
        const AstFuncDecl* currentFuncAstDecl = nullptr;
        std::vector<ActiveLocalFuncCtx> activeLocalFuncs;
        std::vector<ActiveLocalTypeCtx> activeLocalTypes;
        std::vector<ActiveLambdaCtx> activeLambdas;
        std::vector<CaptureBarrier> captureBarriers;
        std::vector<EnclosingThisCtx> enclosingThisStack;
        // 键为需要共享存储的声明，值表示是否存在跨作用域写入
        std::unordered_map<const void*, bool> boxedVarDecls;
        std::vector<LoopCtx> loops;
        int deferDepth = 0;
        std::vector<size_t> deferLoopBases;
        // 记录已登记但尚未退出的清理可能改写的根，按块截断
        std::vector<std::pair<SmartCastKey::RootKind, uint32_t>> deferWrites;
        // 纯结构词法路径（不含兄弟出现序号），配合屏障内同名同路径声明计数与 AMBIG_CAPTURE 标志判定跨版本唯一性
        std::vector<std::string> lexicalPathStack;
        uint32_t declScopeToken = 0u;
        uint32_t nextDeclScopeToken = 1u;
        std::unordered_map<std::string, uint32_t> allDeclCounts;
        std::vector<TypeId> createdLocalTypes;
    };

    // 仅带默认值的局部函数保留声明时可见的名称与类型，调用时仍从实际捕获链取值
    struct LocalDefaultScope {
        decltype(FuncCheckState::scopes) scopes;
        decltype(FuncCheckState::localFuncScopes) functions;
        decltype(FuncCheckState::localTypeScopes) types;
        decltype(FuncCheckState::enclosingThisStack) receivers;
        std::vector<GenericTypeArgScope> arguments;
        std::vector<SymTypeParamScope> symbols;
    };

    struct ScopedLexicalTag {
        FuncCheckState& state;
        bool active = false;
        ScopedLexicalTag(FuncCheckState& st, std::string tag) : state(st), active(true) {
            state.lexicalPathStack.push_back(std::move(tag));
        }
        ~ScopedLexicalTag() {
            if (active && !state.lexicalPathStack.empty()) {
                state.lexicalPathStack.pop_back();
            }
        }
        ScopedLexicalTag(const ScopedLexicalTag&) = delete;
        ScopedLexicalTag& operator=(const ScopedLexicalTag&) = delete;
    };
    std::string currentLexicalPath() const;
    std::string makeDeclCountKey(const std::string& name, uint32_t shadowRank, const std::string& scopePath) const;
    void patchCaptureDeclCounts(HirExpr* root, const std::unordered_map<std::string, uint32_t>& counts);
    void patchLocalTypeCaptureDeclCounts(const std::vector<TypeId>& localTypes, const std::unordered_map<std::string, uint32_t>& counts);
    HirCaptureIdentity makeHirCaptureIdentity(const CaptureOrigin& o) const;
    HirCaptureIdentity makeHirCaptureIdentity(const CaptureOrigin& o, const SymDeclScope& scope) const;
    void collectExprCaptureOrigins(const HirExpr* expr, std::vector<CaptureOrigin>& outOrigins) const;

    void diagError(const std::string& file, const SourceLoc& loc, std::string msg);
    void checkSuspendCallAllowed(const AstExpr& expr, const HirExpr& call);
    void invalidateMutableCapturedSmartCastsOnSuspend();
    void validateSuspendFuncDecl(const AstFuncDecl& decl, const std::string& file);

    // 只以源节点关联本轮检查。跨检查器仅传递已展开、与类型表无关的逻辑身份。
    std::unordered_map<const AstTypeName*, std::string> m_typeFacts;
    std::unordered_map<TypeId, std::string> m_parameterKeys;
    // 链接与归档分别使用闭合类型和符号化声明
    std::string logicalSignature(TypeId tid) const;
    TypeId resolveTypeImpl(const AstTypeName& tn, const std::string& file);
    TypeId resolveTypeName(const AstTypeName& tn, const std::string& file);
    TypeId lookupNamedType(const std::string& name, const std::string& file = "") const;
    uint32_t parseAlignAnnotation(const std::vector<AstAnnotation>& anns, const std::string& file);
    void rejectAlignAnnotation(const std::vector<AstAnnotation>& anns, const std::string& file);
    void rejectInteropAnnotations(const std::vector<AstAnnotation>& anns, const std::string& file, bool allowNative = false, bool allowExternal = false, bool allowParamModes = false);
    bool isExternalCompatibleValueType(TypeId tid, bool allowInlineArray) const;
    bool isStdFfiMemScopeType(TypeId tid) const;
    bool checkMemScopePinArgType(TypeId elemOrValType, const std::string& methodName, const SourceLoc& loc);
    bool isStdFfiNativeCallbackType(const GenericTypeTemplate& tmpl) const;
    bool isStdFfiNativeCallbackFunc(const GenericFuncTemplate& tmpl) const;
    bool checkNativeCallbackFuncType(TypeId fnTid, const std::string& apiName, const SourceLoc& loc, const std::string& file);
    void checkMemberOrCtorVisibility(const StructMeta& meta, const FuncSig& sig, const std::string& label, const SourceLoc& loc);
    bool evalConstExpr(const AstExpr& expr, TypeId expectedType, ConstVal& out, const std::string& file);
    bool checkNoStructCycles();
    bool dfsStructCycle(TypeId cur, std::unordered_map<TypeId, int>& state, const std::string& file, const SourceLoc& loc);

    void reserveAllTypes(const AstTypeDecl& decl, const std::string& file, TypeId outerTypeId, bool isLocal, std::string ownerPath = {});
    void collectAndCheckTypes(HirModule& mod);
    void resolveSupertypesAndCheckInterfaces(HirModule& mod);
    void registerTypeMembers(TypeId tid, HirModule& mod);
    void inferOneTypeUntypedProperties(TypeId tid, HirModule& mod);
    void inferUntypedMemberProperties(HirModule& mod);
    void synthesizeTypeSpecialMembers(StructMeta& meta, HirModule& mod);
    void checkPropertyAccessors(StructMeta& meta, HirModule& mod);
    void validateOperatorFunc(const FuncSig& sig, const std::string& file);
    void validateInfixFunc(const FuncSig& sig, const std::string& file);
    OperatorMatch lookupOperatorMethod(TypeId recvType, const std::string& opName, const std::vector<TypeId>& argTypes, bool allowMutating = false);
    OperatorMatch lookupInfixMethod(TypeId recvType, const std::string& infixName, TypeId rhsType);
    TypeId resolveTypeAlias(const std::string& name, const SourceLoc& useLoc, const std::string& file);
    TypeId resolveGenericTypeAlias(const std::string& name, const std::vector<AstTypeName>& rawTypeArgs, const SourceLoc& useLoc, const std::string& file);
    void analyzeGenericRuntimeTypeUsage();
    void analyzeBoundGenericRuntimeDemands(const std::vector<ModuleFileInput>& files);
    void materializeTypeWitnesses(HirModule& mod);
    bool isContextAllocator(uint32_t fid) const;
    SymTypeId contextArgumentSym(const HirExpr& node, uint32_t index) const;
    std::unordered_map<TypeId, uint64_t> equalityParamMasks(const HirModule& mod, const std::vector<TypeId>& owners) const;
    HirGenericArgBinding classifySymbolicType(TypeId tid) const;
    HirGenericArgBinding classifyCurrentFuncTypeName(const AstTypeName& tn) const;
    std::vector<HirGenericArgBinding> buildCallArgBindings(const AstExpr& expr, const std::vector<TypeId>& resolvedArgs, const std::vector<AstTypeName>& explicitTypeArgs) const;
    std::unique_ptr<HirExpr> resolveGenericTopLevelFuncRefExpr(const AstExpr& expr, const std::string& name, const std::vector<TypeId>& expParams, TypeId expRet, bool hasFnExp, TypeId expectedType);
    bool checkNotMaterializedNullableNothing(TypeId t, const SourceLoc& loc, const std::string& file, const char* context);
    bool checkTypeParamConstraints(const std::vector<AstTypeParam>& tps, const std::vector<AstWhereConstraint>& wheres, const std::vector<TypeId>& args, const SourceLoc& loc, const std::string& file);
    TypeId resolveSharedRefTypeParamBinding(const std::string& tpName, const std::vector<AstTypeParam>& tps, const std::vector<AstWhereConstraint>& wheres, const std::string& file);
    TypeId instantiateGenericType(const std::string& baseName, const std::vector<TypeId>& rawArgs, const SourceLoc& loc, const std::string& file);
    void drainPendingGenericInstantiations(HirModule& mod);
    void unifyTypeName(const AstTypeName& pattern, TypeId concrete, const std::unordered_set<std::string>& paramSet, std::unordered_map<std::string, TypeId>& inferred);
    bool tryInferGenericArgs(const std::vector<AstTypeParam>& tps, const AstTypeName* receiverAst, TypeId actualRecvType, const std::vector<AstParam>& params, const std::vector<TypeId>& argTypes, const AstTypeName* retAst,
                             TypeId expectedRetType, const std::vector<TypeId>& explicitArgs, std::vector<TypeId>& outArgs);
    uint32_t instantiateGenericFunc(const GenericFuncTemplate& tmpl, size_t tmplId, const std::vector<TypeId>& rawArgs, const SourceLoc& loc, bool& outUsedSharing, TypeId& outLogicalRetType, std::vector<TypeId>& outLogicalParamTypes);
    std::vector<const GenericFuncTemplate*> visibleGenericFunctions(const std::string& name) const;
    std::unique_ptr<HirExpr> tryResolveGenericFuncCall(const AstExpr& expr, const std::string& name, const std::vector<const GenericFuncTemplate*>& cands, const std::vector<AstCallArgView>& argViews, TypeId expectedType,
                                                       bool hasFallback = false);
    SymTypeId implicitReceiverSym(const EnclosingThisCtx& context);
    void bindImplicitMutatingReceiver(HirLValue& dst, const EnclosingThisCtx& context, const std::string& name, const SourceLoc& loc);
    std::unique_ptr<HirExpr> tryResolveGenericExtCall(const AstExpr& expr, std::unique_ptr<HirExpr>& recv, const std::string& mName, const std::vector<AstCallArgView>& argViews, const AstExpr* rawRecvAst, TypeId expectedType,
                                                      const EnclosingThisCtx* implicitThis = nullptr, bool hasFallback = false);
    std::unique_ptr<HirExpr> tryResolveGenericMethodCall(const AstExpr& expr, TypeId recvType, std::unique_ptr<HirExpr>& recv, const std::string& mName, const std::vector<AstCallArgView>& argViews, const AstExpr* rawRecvAst,
                                                         TypeId expectedType, const EnclosingThisCtx* implicitThisCtx = nullptr, bool hasFallback = false);
    std::unique_ptr<HirExpr> resolveGenericMethodRefExpr(const AstExpr& expr, TypeId recvType, std::unique_ptr<HirExpr>* recvHirPtr, const StructMeta& meta, const std::string& mName, bool isUnbound, const std::vector<TypeId>& expParams,
                                                         TypeId expRet, bool hasFnExp, TypeId expectedType);
    std::unique_ptr<HirExpr> tryResolveGenericTypeCtorCall(const AstExpr& expr, const std::string& typeName, const std::vector<AstCallArgView>& argViews, TypeId expectedType);
    std::unique_ptr<HirExpr> tryResolveGenericEnumVariantCall(const AstExpr& expr, const std::string& enumName, const std::string& varName, const std::vector<AstCallArgView>& argViews, TypeId expectedType);
    bool extractResultTypes(TypeId tid, TypeId& outOkType, TypeId& outErrType) const;
    TypeId ensureBoxedClass(TypeId valueType, const SourceLoc& loc);
    std::unique_ptr<HirExpr> wrapUncheckedRefCastIfNeeded(std::unique_ptr<HirExpr> expr, TypeId targetType);
    std::vector<HirAnnotation> checkAnnotations(const std::vector<AstAnnotation>& anns, const std::string& file, std::vector<TypeId>* outDslMarkers = nullptr);
    std::vector<TypeId> collectDslMarkersForType(TypeId tid) const;
    bool isReceiverBlockedByDslMarker(size_t targetThisIdx) const;
    struct ExtPropMatch {
        bool found = false;
        bool isMemberExt = false;
        size_t dispatchThisIdx = 0;
        const ExtensionPropMeta* prop = nullptr;
    };
    struct ExtFuncMatch {
        bool found = false;
        bool hasGeneric = false;
        bool isMemberExt = false;
        size_t dispatchThisIdx = 0;
        uint32_t funcId = INVALID_LIR_ID;
    };
    void checkExtensionPropBodies(HirModule& mod);
    void checkExtensionPropBody(const ExtensionPropMeta& ep, HirModule& mod);
    ExtPropMatch lookupExtensionProp(TypeId recvType, const std::string& propName, const SourceLoc& loc);
    ExtFuncMatch resolveExtensionCall(TypeId recvType, const std::string& fnName, const std::vector<AstCallArgView>& args, const AstExpr& call);
    void projectInheritedMembers(StructMeta& meta);
    FuncSig logicalMethod(const StructMeta& meta, uint32_t id) const;
    void validateTypeInterfaceOverrides(StructMeta& meta, HirModule& mod);
    void resolveOneTypeDelegatedProperties(TypeId tid, bool preserveOuterState, HirModule& mod);
    void resolveDelegatedMemberProperties(HirModule& mod);
    void checkInterfaceDefaults(HirModule& mod);
    bool resolvePropertyDelegate(TypeId delegateType, bool isVal, TypeId expectedPropType, SourceLoc loc, const std::string& file, uint32_t& outGetFn, uint32_t& outSetFn, bool& outSetMutating, TypeId& outPropType);
    void ensureGlobalTypeResolved(const GlobalInfo* gb, const SourceLoc& useLoc);
    void checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, const std::string& file, HirModule& mod);
    void checkFunction(uint32_t funcId, HirModule& mod);
    void checkTypePrimaryCtor(StructMeta& meta, HirModule& mod);
    void checkTypeSecondaryCtor(StructMeta& meta, size_t secIdx, uint32_t funcId, HirModule& mod);
    void checkSingletonInit(StructMeta& meta, HirModule& mod);
    TypeId checkLocalOrAnonType(const AstTypeDecl& decl, bool isAnonymous, TypeId expectedType);

    std::unique_ptr<HirExpr> checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition, SymTypeId expectedSym = INVALID_SYM_TYPE_ID, ConditionFacts* condition = nullptr);
    std::unique_ptr<HirExpr> checkExprImpl(const AstExpr& expr, TypeId expectedType, bool isStmtPosition, ConditionFacts* condition);

    struct TemplateFact {
        SymbolicType type;
        const AstFuncDecl* target = nullptr;
        std::vector<const AstFuncDecl*> candidates;
        std::vector<AstTypeName> arguments;
        std::vector<std::string> argumentKeys;
    };
    std::unordered_map<const AstExpr*, TemplateFact> m_templateFacts;
    std::unordered_map<TypeId, std::string> m_parameters;
    bool m_analyzingDemands = false;
    bool m_collectDemandBindings = false;
    const AstFuncDecl* m_demandInspecting = nullptr;
    TypeId m_demandInspectingOwner = INVALID_TYPE_ID;
    std::unordered_map<TypeId, uint32_t> m_demandFuncParamIndex;
    std::unordered_map<TypeId, uint32_t> m_demandOwnerParamIndex;
    std::unordered_map<const AstExpr*, HirGenericArgBinding> m_symExprCheckBindings;
    std::unordered_map<const AstWhenCondition*, HirGenericArgBinding> m_symWhenCondBindings;
    std::unordered_map<const AstExpr*, std::vector<HirGenericArgBinding>> m_symCallArgBindings;
    std::unordered_map<const AstFuncDecl*, std::vector<bool>> m_declParamNeedsWitness;
    std::unordered_map<const AstFuncDecl*, std::vector<bool>> m_declParamForceSpecialize;
    std::unordered_map<const AstTypeDecl*, std::vector<bool>> m_typeDeclParamNeedsRuntime;
    std::unordered_map<std::string, HirEmbeddedBodyDep> m_recordedConstDeps;
    TypeId m_inspectingOwner = INVALID_TYPE_ID;
    const AstFuncDecl* m_inspecting = nullptr;
    const AstTypeDecl* m_inspectingType = nullptr;
    bool m_collectTemplate = false;
    bool m_observing = false;
    bool m_dependent = false;
    bool m_preMaterializingSharedType = false;
    AstTypeName symbolicArgument(TypeId type) const;
    bool dependsOnParameter(TypeId type) const;
    void inspectTemplates(HirModule& mod, TypeChecker& destination);

    YK_NOINLINE std::unique_ptr<HirExpr> checkLiteralExpr(const AstExpr& expr, TypeId expectedType);
    YK_NOINLINE std::unique_ptr<HirExpr> checkStringTemplateExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkThisExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkObjectExpr(const AstExpr& expr, TypeId expectedType);
    YK_NOINLINE std::unique_ptr<HirExpr> checkIdentExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkMemberAccessExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkSafeMemberAccessExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkIndexAccessExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkUnaryExpr(const AstExpr& expr, TypeId expectedType, ConditionFacts* condition);
    YK_NOINLINE std::unique_ptr<HirExpr> checkNullAssertExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkPropagateExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkTypeCheckExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkTypeCastExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkBinaryExpr(const AstExpr& expr, TypeId expectedType, ConditionFacts* condition);
    YK_NOINLINE std::unique_ptr<HirExpr> checkLambdaOrFuncRefSamExpr(const AstExpr& expr, TypeId expectedType);
    YK_NOINLINE std::unique_ptr<HirExpr> checkIfExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);
    YK_NOINLINE std::unique_ptr<HirExpr> checkReturnExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkBreakOrContinueExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkBlock(const AstExpr& blockExpr, TypeId expectedType, bool isStmtPosition);
    YK_NOINLINE std::unique_ptr<HirExpr> checkWhenExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);
    YK_NOINLINE std::unique_ptr<HirExpr> checkCallExpr(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkInlineArrayCtor(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkInlineArrayOf(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkArrayCtor(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkArrayOf(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkEmptyArrayCall(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> buildArrayAllocHir(TypeId arrTid, std::unique_ptr<HirExpr> sizeHir, const SourceLoc& loc, SymTypeId elemSym);
    std::unique_ptr<HirExpr> buildCompactArrayFromElems(TypeId elemType, const std::vector<AstCallArgView>& views, bool returnArrayType, const SourceLoc& callLoc, SymTypeId declaredElemSym);
    std::unique_ptr<HirExpr> checkZeroedCall(const AstExpr& expr, TypeId expectedType);
    bool isZeroInitializableType(TypeId tid, const std::string& callerFile, std::string* outReason = nullptr, std::unordered_set<TypeId>* visiting = nullptr) const;
    static bool isPureZeroInitExpr(const HirExpr* expr);
    static bool astTypeUsesUnwrappedTypeParam(const AstTypeName& tn, const std::unordered_set<std::string>& tparams, std::string& outParam);
    void checkBlockStatements(const AstExpr& block, HirExpr& out, const AstExpr* doCondition = nullptr);
    YK_NOINLINE void checkDeferSuffix(const AstExpr& block, HirExpr& out, const AstExpr* doCondition, size_t first);
    std::unique_ptr<HirStmt> checkStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkVarDeclStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkDestructureDeclStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkAssignStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkIncDecStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkWhileStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkDoWhileStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkForStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkDeferStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkLocalTypeStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkExprStmt(const AstStmt& stmt);
    YK_NOINLINE std::unique_ptr<HirStmt> checkLocalFuncStmt(const AstFuncDecl& decl);
    bool checkLValue(const AstExpr& expr, HirLValue& out, bool requireWritable, std::string& outErrReason);
    bool canAccessProperty(AstVisibility visibility, TypeId owner, const std::string& module, const FileScope* caller, uint32_t fileId = 0) const;
    bool canAccessGrant(const AccessGrant& grant, const FileScope* caller) const;
    bool canAccessContract(const AccessContract& contract, const FileScope* caller, bool requirePublicInline = false) const;
    void checkAccessContract(const AccessContract& contract, const SourceLoc& loc, const std::string& diagTarget, const std::string& name, bool isSetter = false);
    void checkPropertyAccess(const PropertyAccess& prop, TypeId owner, const std::string& module, const SourceLoc& loc, bool write = false, uint32_t fileId = 0);
    bool canAccessInterfaceSlot(const InterfaceSlotSpec& slot, const FileScope* caller) const;
    void checkInterfaceSlotAccess(const InterfaceSlotSpec& slot, const SourceLoc& loc, std::string_view kindLabel = "method");
    bool isTypeVisibleAndDegradeAnon(TypeId& ioType, AstVisibility vis, const SourceLoc& loc, const std::string& file);
    void checkPublicInlineAccess(AstVisibility targetVis, bool targetPublishedApi, const std::string& targetName, const SourceLoc& loc);
    bool hasPublishedApiAnnotation(const std::vector<AstAnnotation>& anns, AstVisibility vis, const std::string& file);
    bool isSameOrNestedTypeAccess(TypeId ownerType) const;
    TypeId commonReferenceType(TypeId a, TypeId b);
    bool exprUsesFieldKeyword(const AstExpr* expr) const;
    struct FieldAssignState {
        std::unordered_set<uint32_t> def;
        std::unordered_set<uint32_t> maybe;
        bool diverges = false;
    };
    void analyzeHirFieldAssignments(const HirExpr& expr, uint32_t selfLocalId, TypeId ownerType, const std::string& file, FieldAssignState& state, bool inLoop = false);
    bool isWhenHirExhaustive(const HirExpr& expr);

    enum class OverloadMatch {
        Selected,
        NotApplicable,
        Rejected
    };
    template <class Candidate>
    OverloadMatch matchOverloadImpl(const std::vector<Candidate>& candidates, const std::vector<AstCallArgView>& callArgs, Candidate& matched, const SourceLoc& callLoc, const std::string& funcDisplayName, const StructMeta* ownerMeta,
                                    bool hasFallback, const std::unordered_map<uint32_t, int>* extensionPriorities);
    OverloadMatch matchOverload(const std::vector<uint32_t>& candidates, const std::vector<AstCallArgView>& callArgs, uint32_t& outMatchedId, const SourceLoc& callLoc, const std::string& funcDisplayName,
                                const StructMeta* ownerMeta = nullptr, bool hasFallback = false, const std::unordered_map<uint32_t, int>* extensionPriorities = nullptr);
    OverloadMatch matchOrdinaryMethod(const AstExpr& expr, const StructMeta& meta, const std::string& name, const std::vector<AstCallArgView>& args, uint32_t& matchedId, bool hasFallback = false);
    template <class Signature>
    const Signature* matchSimpleOverload(const std::vector<const Signature*>& candidates, const std::vector<AstCallArgView>& callArgs, const SourceLoc& callLoc, const std::string& funcDisplayName, bool* notApplicable = nullptr);
    int scoreArgument(const AstExpr& arg, TypeId expected, const PrecheckedArgs& prechecked, size_t index);
    static TypeId spreadElementType(const TypeTable& types, TypeId container);
    static size_t genericParameter(const std::vector<AstCallArgView>& args, size_t i, const std::vector<AstParam>& params, size_t vararg);
    std::vector<TypeId> inferenceInputs(const std::vector<AstCallArgView>& args, const std::vector<AstParam>& params, const std::vector<TypeId>& types, size_t vararg);
    bool probeGenericParameters(const GenericFuncTemplate& tmpl, const std::vector<TypeId>& inferred, bool checkConstraints, std::vector<TypeId>& params, TypeId* receiver = nullptr, TypeId* result = nullptr);
    bool trialLambdaParameters(const AstTypeName& type, const std::string& file, const std::unordered_map<std::string, TypeId>& partial, const AstExpr* probe, std::vector<TypeId>& params);
    std::optional<int> scoreGenericArguments(const std::vector<AstCallArgView>& args, const std::vector<AstParam>& params, const std::vector<TypeId>& types, const PrecheckedArgs& prechecked, size_t vararg, bool hasFallback);
    TypeId bindVararg(const AstFuncDecl& decl, size_t index, const std::string& file, TypeId element, size_t prefix, int32_t& varargIndex, TypeId& varargType, SymTypeId* elementSym = nullptr);
    TypeId varargListType(TypeId element, const SourceLoc& loc, const std::string& file);
    void projectVararg(FuncSig& sig, const std::vector<TypeId>& params) const;
    const InterfaceMethodSig* slotMethod(const InterfaceSlotSpec& slot) const;
    const InterfaceMethodSig* defaultProvider(HirInterfaceMethod origin) const;
    void interfaceContractError(TypeId owner, const std::string& file, SourceLoc loc, std::string message);
    static int visibilityRank(AstVisibility vis);
    static AstVisibility widerVisibility(AstVisibility a, AstVisibility b);
    static bool isVisibilityNarrower(AstVisibility actual, AstVisibility required);
    static const char* visibilityName(AstVisibility vis);
    std::string accessGrantModule(const AccessGrant& grant) const;
    AccessContract makeAccessContract(AstVisibility visibility, TypeId ownerType, const std::string& ownerModule, bool isPublishedApi, uint32_t ownerFileId = 0) const;
    void addAccessGrant(AccessContract& contract, AccessGrant grant) const;
    void mergeAccessContracts(AccessContract& dst, const AccessContract& src) const;
    const AccessGrant* firstUncoveredAccessGrant(const AccessContract& actual, const AccessContract& required) const;
    bool accessContractCovers(const AccessContract& actual, const AccessContract& required) const;
    void checkOverrideAccess(TypeId owner, const std::string& file, SourceLoc loc, std::string_view kind, const std::string& name, const AccessContract& required, const AccessContract& actual);
    void checkOverrideReturn(TypeId owner, const std::string& file, const AstFuncDecl& method, TypeId expected, TypeId actual);
    void checkOverrideDefaults(TypeId owner, const std::string& file, const AstFuncDecl& method);
    void mergeInterfaceContract(TypeId owner, const std::string& file, SourceLoc loc, TypeId expected, ArgumentDefaults& defaults, const InterfaceSlotSpec& incoming);
    void projectArgumentDefaults(ArgumentDefaults& defaults, TypeId owner, const std::vector<TypeId>& parents);
    const InterfaceMethodSig* interfaceDefaultMethod(const FuncSig& sig) const;
    std::optional<InterfacePropView> interfaceProperty(TypeId type, const std::string& name) const;
    std::unique_ptr<HirExpr> checkPropertyCall(const AstExpr& expr, std::unique_ptr<HirExpr> recv, const std::string& name, TypeId expectedType);
    void collectInterfaceMethods(TypeId type, const std::string& name, std::vector<const InterfaceSlotSpec*>& candidates) const;
    std::vector<HirCallArgInit> checkInterfaceCallArgs(const std::vector<AstCallArgView>& args, const InterfaceSlotSpec& slot, SymTypeId receiver);
    bool checkLiteralFitsType(const AstExpr& litExpr, TypeId targetType, uint64_t& outBits, std::string& outErr);
    int scoreLiteralSpecificity(const AstExpr& expr, TypeId candidateParamType) const;
    std::vector<HirCallArgInit> checkAndOrderCallArgs(const std::vector<AstCallArgView>& callArgs, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, const std::vector<const AstExpr*>& paramDefaults,
                                                      size_t paramOffset, const std::vector<ExternalParamMode>* externalParamModes = nullptr, const FuncSig* inlineCalleeSig = nullptr, const CallArgSyms& argSyms = {},
                                                      const LocalDefaultScope* lexical = nullptr, ArgumentDefaults defaults = {});
    std::vector<AstCallArgView> buildCallArgViews(const std::vector<AstCallArg>& callArgs, const AstExpr* trailingLambda, const std::string& implicitLabel) const;
    TypeId namedReferenceReceiver(const AstExpr& expr, std::string& path, const GenericTypeTemplate*& generic);
    TypeId inferReferenceOwner(const AstExpr& expr, const std::string& name, const GenericTypeTemplate& tmpl, const std::vector<TypeId>& params, TypeId result);
    std::optional<int> probeGenericReference(const GenericFuncTemplate& tmpl, const StructMeta* owner, const std::vector<TypeId>& params, TypeId result, bool suspend, std::vector<TypeId>& inferred, bool checkConstraints = true);
    bool canMatchLambdaOrFuncRef(const AstExpr& argAst, TypeId expectedType, int& outMatchScore, ReferenceReceiver receiver);
    enum class InlineArgMode : uint8_t {
        Ordinary,
        Direct,
        Crossinline
    };
    std::vector<InlineArgMode> inlineArgModes(const FuncSig* sig) const;
    std::unique_ptr<HirExpr> checkArgumentValue(const AstExpr& expr, TypeId expectedType, SymTypeId expectedSym, const std::string& label, InlineArgMode mode);
    std::unique_ptr<HirExpr> checkDefaultExprImpl(const AstExpr& expr, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, size_t maxParamIdx, const std::vector<SymTypeId>& paramSyms,
                                                  bool canSuspend, const std::vector<InlineArgMode>& modes = {}, const LocalDefaultScope* lexical = nullptr);
    std::vector<const AstExpr*> m_activeDefaults;

    void collectBoxedVarDeclsForFunc(const AstFuncDecl& astFunc);
    void collectBoxedVarDeclsForExpr(const AstExpr* expr);
    void collectBoxedVarDeclsForTypeBody(const AstTypeDecl& st, bool includeInit, const AstExpr* extraExpr = nullptr, const std::vector<AstParam>* extraParams = nullptr);
    TypeId getOrCreateVarBoxClass(TypeId valueType);
    const SamWrapperInfo* getOrCreateSamWrapper(TypeId ifaceType);
    bool extractFunInterfaceMethodSig(TypeId ifaceType, InterfaceMethodSig& outSig) const;
    TypeId unwrapFunExpected(TypeId expectedType) const;
    bool checkTypeCheckAndCastTargetAllowed(TypeId targetType, const SourceLoc& loc, const char* op) const;
    std::unique_ptr<HirExpr> wrapSamLambdaOrFuncRef(TypeId samIfaceType, const AstExpr& argAst, const SourceLoc& loc, const std::string& implicitLabel, SymTypeId samIfaceSym);
    YK_NOINLINE std::unique_ptr<HirExpr> checkLambdaExpr(const AstExpr& expr, TypeId expectedType, const std::string& implicitLabel, bool isInlineLambda = false, bool isCrossinline = false,
                                                         const std::vector<TypeId>* overrideParamTypes = nullptr, bool overrideIsRecvFn = false, SymTypeId overrideSym = INVALID_SYM_TYPE_ID, bool overrideIsSuspend = false);
    YK_NOINLINE std::unique_ptr<HirExpr> checkFuncRefExpr(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkClosureCall(const AstExpr& expr, std::unique_ptr<HirExpr> calleeHir, const std::vector<AstCallArgView>& args);

    uint32_t& localIdCounter();
    uint32_t allocLocalId();
    void pushScope();
    void popScope();
    bool declareLocal(const std::string& name, LocalBinding binding, const SourceLoc& loc);
    const LocalBinding* lookupLocal(const std::string& name, size_t* outScopeIdx = nullptr) const;
    bool hasCrossedBarrierForScope(size_t originScopeIdx) const;
    CaptureOrigin makeLocalCaptureOrigin(const std::string& name, const LocalBinding& lb, size_t originScopeIdx) const;
    CaptureOrigin makeThisCaptureOrigin(const EnclosingThisCtx& tctx) const;
    std::unique_ptr<HirExpr> buildCapturedStorageReadExpr(const CaptureOrigin& origin, const SourceLoc& loc);
    std::unique_ptr<HirExpr> buildLocalValueReadExpr(const std::string& name, const LocalBinding& lb, size_t originScopeIdx, const SourceLoc& loc);
    std::unique_ptr<HirExpr> buildThisRefExpr(const EnclosingThisCtx& tctx, const SourceLoc& loc);
    std::unique_ptr<HirExpr> buildThisRefExpr(const SourceLoc& loc);
    const LocalFuncInfo* lookupLocalFunc(const std::string& name) const;
    const std::vector<uint32_t>* lookupLocalFuncOverloads(const std::string& name) const;
    const GlobalInfo* lookupGlobal(const std::string& name) const;
    const GlobalInfo* lookupGlobalInFile(const std::string& name, const std::string& file) const;
    GlobalInfo* lookupGlobalInFileMut(const std::string& name, const std::string& file);
    bool applyPrecomputedConst(const AstPrecomputedConst& pc, TypeId annotType, ConstVal& out);
    bool ensureGlobalConstEvaluated(GlobalInfo& gi);
    bool ensurePropConstEvaluated(StructMeta& meta, PropMeta& pm);
    std::unique_ptr<HirFunction> makeNestedFunction(uint32_t id, const SourceLoc& loc) const;
    std::unique_ptr<HirExpr> makeConstValExpr(const ConstVal& cv, const SourceLoc& loc, const std::string& owner, const std::string& contractKey);
    uint64_t computeConstValHash(const ConstVal& cv) const;
    void recordDepConstContract(const std::string& ownerModule, const std::string& contractKey, const ConstVal& cv, const std::string& useFile, std::vector<std::string>& origins);
    bool lookupBoundaryConstant(const std::string& typeName, const std::string& memberName, ConstVal& outVal) const;
    uint32_t nextLoopId();

    bool exprAlwaysDiverges(const HirExpr& expr) const;
    bool stmtAlwaysDiverges(const HirStmt& stmt) const;

    // 多文件 / 多模块 / 命名空间 / 可见性 / 契约指纹辅助（typechecker_modules.cpp）
    const FileScope* currentFileScope() const;
    const FileScope* fileScopeByPath(const std::string& path) const;
    bool isModuleApiDep(const std::string& modName) const;
    int matchSymbolInFileScope(const FileScope* cur, const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, const std::string& queryName) const;
    int matchSymbolInCurrentFile(const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, const std::string& queryName) const;
    TypeAliasInfo* lookupTypeAliasInfo(const std::string& queryName, const std::string& file = "");
    const TypeAliasInfo* lookupTypeAliasInfo(const std::string& queryName, const std::string& file = "") const;
    const GenericTypeTemplate* lookupGenericTypeTemplate(const std::string& queryName, const std::string& file = "") const;
    bool canPreMaterializeSharedGeneric(const GenericTypeTemplate& gt) const;
    void checkPrivateDepLeak(const std::string& targetOwnerModule, const std::string& symbolName, const SourceLoc& loc, const std::string& file);
    void checkTypePrivateDepLeak(TypeId tid, const SourceLoc& loc, const std::string& file);
    void checkSignatureVisibility(TypeId tid, AstVisibility declVis, bool declPublishedApi, const SourceLoc& loc, const std::string& file);
    void checkNativeSignature(TypeId tid, const SourceLoc& loc, const std::string& file, int depth = 0);
    bool isPublicHostContractNominalType(TypeId tid) const;
    void checkGenericTemplatesForPrivateDepLeaks();
    std::string canonicalTypeSigString(TypeId tid) const;
    std::string logicalTypeContractKey(TypeId tid, bool stripPriv) const;
    HirModule::GenericDeclLogicalKeys buildGenericDeclLogicalKeys(TypeId canon) const;
    // 正式类型检查期间直接维护的声明级逻辑类型表与辅助方法（替代 DeclKeyTrialCtx 试检）
    SymTypeTable m_symTypes;
    std::vector<SymTypeParamScope> m_symTypeParamStack;
    bool m_symTypeActive = false;
    mutable std::unordered_map<const void*, SymDeclId> m_symDeclIds;
    std::unordered_map<std::string, TypeId> m_symDeclCanonCache;
    std::unordered_map<uint64_t, TypeId> m_ifaceByHash;
    size_t m_ifaceByHashCount = 0u;
    // 声明身份以 AST 声明为准，同一声明的所有实例共享同一身份
    SymDeclId symDeclOf(const void* decl) const;
    SymDeclId symDeclOfType(TypeId tid) const;
    SymDeclScope currentSymDeclScope() const;
    TypeId findCanonBySymDecl(const std::string& declMangle);
    // 泛型声明的归一化名称；非泛型类型为空
    std::string symDeclMangleOf(TypeId tid) const;
    // 取类型在指定泛型声明（自身或其父接口）上的符号实参
    bool extractSymArgsByDecl(SymTypeId sym, const std::string& declMangle, std::vector<SymTypeId>& outArgs);
    mutable std::unordered_map<const AstTypeAliasDecl*, SymTypeId> m_symTypeAliasCache;
    std::unordered_map<TypeId, std::vector<std::string>> m_typeCaptureDeclCountKeys;
    std::unordered_map<TypeId, std::vector<uint32_t>> m_typeCaptureDeclCounts;
    SymTypeId concreteSym(TypeId tid);
    SymTypeId resolveSymTypeName(const AstTypeName& tn, const std::string& file);
    SymTypeId resolveSymTypeNameImpl(const AstTypeName& tn, const std::string& file, const std::unordered_map<std::string, SymTypeId>& aliasBindings, std::unordered_set<const AstTypeAliasDecl*>& activeAliases);
    SymTypeId lookupSymTypeParam(const std::string& name, TypeId* outBound = nullptr, std::string* outFile = nullptr, const std::vector<const AstTypeName*>** outBoundAsts = nullptr) const;
    std::string formatSymType(SymTypeId id, bool forFuncSig) const;
    SymTypeId commonBranchSymType(SymTypeId sa, SymTypeId sb, TypeId concreteCommon);
    // 值类型且没有任何被擦除的引用实参：该实参的实例必定单独特化
    bool isExactValueType(TypeId type) const;
    // 具体类型只有在不含当前任一形参的绑定时才能证明与外层形参无关；否则返回 Unknown，不得充当来源证据
    SymTypeId independentConcreteSym(TypeId tid);
    TypeId lookupTypeParamBinding(const std::string& name) const;
    // 当前表达式期望类型的符号来源；调用者未提供时只采信与形参无关的具体类型
    SymTypeId expectedSymOf(TypeId expectedType);
    // 数组构造的元素类型来源：显式类型实参，其次期望的数组类型；都没有时返回无效值，由元素决定
    SymTypeId declaredElemSymType(const AstExpr& expr, TypeId expectedType);
    // 节点未登记符号类型时，按其引用的真实声明推导
    SymTypeId symTypeOf(const HirExpr& expr);
    SymTypeId memberSymType(SymTypeId memberSym, SymTypeId recvSym, TypeId declOwner, TypeId resultType);
    SymTypeId calleeResultSymType(const HirExpr& call);
    SymTypeId funcResultSymType(uint32_t funcId, SymTypeId recvSym, TypeId resultType);
    SymTypeId operatorResultSymType(const OperatorMatch& op, SymTypeId recvSym);
    // userIndex 不计接收者
    SymTypeId operatorParamSymType(const OperatorMatch& op, SymTypeId recvSym, size_t userIndex);
    SymTypeId propSymType(const PropMeta& prop, TypeId owner, SymTypeId ownerSym, TypeId resultType);
    SymTypeId variantFieldSymType(TypeId enumType, uint32_t ordinal, size_t field, SymTypeId enumSym, TypeId resultType);
    // 函数引用自身没有书写类型：优先取被引用声明在当前环境中的签名，其次取期望的函数类型
    SymTypeId funcRefSymType(uint32_t funcId, SymTypeId recvSym, size_t firstParam, const std::vector<TypeId>& userParams, TypeId retType);
    SymTypeId slotRefSymType(const InterfaceMethodSig& slot, SymTypeId recvSym, bool openRecv);
    // 按名书写的非泛型类型；泛型类型的实参不在此处可见，返回 INVALID
    SymTypeId namedTypeSym(TypeId type);
    // 类型体内以自身形参书写的所属类型
    SymTypeId enclosingTypeSym(TypeId type);
    SymTypeId extPropSymType(const ExtPropMatch& match, SymTypeId recvSym);
    SymTypeId safeReceiverSymType(const HirExpr& recv, bool isResult);
    SymTypeId resultErrSymType(const HirExpr& result);
    void attachFuncRefSym(HirExpr& closure, SymTypeId signatureSym, TypeId expectedType);
    // 数组、区间等内建容器的元素类型
    SymTypeId elemSymType(SymTypeId containerSym) const;
    // 解构按真实 componentN 绑定，来源由被解构值的符号类型给出；找不到时报告诊断并返回无效值
    SymTypeId bindDestructureComponent(TypeId srcType, SymTypeId srcSym, size_t index, const SourceLoc& loc, HirDestructureBinding& out);
    SymTypeId bindingSymType(const AstTypeName* annot, SymTypeId valueSym);
    // 语言不因 == null 收窄的类型：其相等比较经动态分派，不产生智能转换
    bool isNullCheckOpaque(TypeId type) const;
    // 该类型在某个实例中可能为空：本实例的具体类型可空，或来源是可以绑定可空类型的形参
    bool mayBeNullable(TypeId type, SymTypeId sym);
    bool dependsOnInstance(SymTypeId sym) const;
    // 形参的声明上界是否保证其实参总是实现该非泛型接口
    bool symParamImplements(SymTypeId param, TypeId iface) const;
    enum class SymNarrowing : uint8_t {
        Always,
        Never,
        PerInstance
    };
    SymNarrowing classifyNarrowing(SymTypeId src, TypeId srcType, SymTypeId target, TypeId targetType);
    // 来源为 src 的值通过 target 类型检查后的来源；收窄是否生效随实例变化时为 Unknown
    SymTypeId narrowedSymType(SymTypeId src, TypeId srcType, SymTypeId target, TypeId targetType);
    // 同一引用先后得到两个收窄结论时合并后的来源，isReplaced 为本实例中后者是否取代前者
    SymTypeId stackedFactSym(const SmartCastFact& prior, const SmartCastFact& next, bool isReplaced);
    // 局部变量赋值后的来源；target 为声明类型，value 为右值
    SymTypeId assignedSymType(SymTypeId target, SymTypeId value);
    SymTypeId instanceNarrowed();
    // is / as 的目标类型；以枚举变体书写时目标不是类型名，来源由被检查的值给出
    SymTypeId checkTargetSymType(const AstTypeName& target, TypeId targetType, bool isVariant);
    // for 循环元素类型按实际选定的迭代协议求出
    SymTypeId forElemSymType(const HirStmt& loop, SymTypeId iterableSym, TypeId elemType);
    SymTypeId slotResultSymType(uint64_t ifaceHash, uint32_t slotIdx, SymTypeId recvSym, TypeId resultType);
    TypeId interfaceByHash(uint64_t ifaceHash);
    bool isAnyArgSymParamDependent(const std::vector<SymTypeId>& argSyms) const;
    bool canSymArgOverlapParam(SymTypeId argSym, TypeId expectedParamType) const;
    void unifySymTypeName(const AstTypeName& pattern, SymTypeId actualSym, const std::string& file, const std::unordered_set<std::string>& paramSet, std::unordered_map<std::string, SymTypeId>& inferred,
                          std::unordered_set<const AstTypeAliasDecl*>& activeAliases);
    // 逐个求出被调声明的类型参数；未能证明的位置为 Unknown 或 InstDependent
    // forArguments 表示为检查实参求值，此时期望类型与 Lambda 返回类型都已计入具体推断结果
    std::vector<SymTypeId> inferSymTypeArgs(const SymCallSite& site, const std::vector<std::pair<uint32_t, SymTypeId>>& argSyms, bool forArguments);
    std::vector<std::pair<uint32_t, SymTypeId>> collectArgSyms(const SymCallSite& site, const std::vector<HirCallArgInit>& callArgs);
    SymTypeSubst makeCallSubst(const SymCallSite& site, SymTypeId memberSym, std::vector<SymTypeId> typeArgs);
    PrecheckedArgs precheckArgs(const std::vector<AstCallArgView>& argViews, ArgumentCheck mode, std::span<const TypeId> expected = {});
    SymCallSite makeFuncCallSite(const GenericFuncTemplate& tmpl, const AstExpr& expr, TypeId expectedType, SymTypeId recvSym);
    void prepareCallSite(SymCallSite& site, const std::vector<AstCallArgView>& argViews, const PrecheckedArgs& preArgs);
    // 推断阶段试检 Lambda 实参时其函数类型的来源，尚未推断出的位置为 Unknown
    SymTypeId trialLambdaSym(SymCallSite site, const std::vector<AstCallArgView>& argViews, const PrecheckedArgs& preArgs, const GenericFuncTemplate& tmpl, const AstTypeName& lambdaType);
    CallArgSyms callArgSymsOf(const SymCallSite& site);
    CallArgSyms callArgSymsOf(const FuncSig& sig, SymTypeId recvSym, const std::vector<TypeId>& paramTypes);
    CallArgSyms slotArgSymsOf(const InterfaceMethodSig& slot, SymTypeId recvSym);
    CallArgSyms variantArgSymsOf(TypeId enumType, uint32_t ordinal, SymTypeId enumSym, const std::vector<TypeId>& fieldTypes);
    void bindOwnerTypeParams(TypeId owner, SymTypeId recvSym, std::unordered_map<std::string, SymTypeId>& out);
    // 除选定候选外是否还有元数相容的泛型重载，此时选择结果可能随实例改变
    static bool hasRivalByArity(const std::vector<const AstFuncDecl*>& candidates, const AstFuncDecl* chosen, size_t argCount);
    // 接收者的符号类型为成员声明引用到的所属类型及其父接口形参提供实参；提供不出的显式登记为缺失
    SymTypeSubst makeOwnerSubst(SymTypeId memberSym, SymTypeId recvSym, TypeId declaringOwnerCanon);
    // 结果跨越声明边界前的最终判据：出现当前环境以外的形参即来源丢失
    SymTypeId confineSymType(SymTypeId sym);
    SymTypeId substituteOwnerSymType(SymTypeId memberSym, SymTypeId ownerSym, TypeId declaringOwnerCanon);
    // 求出调用结果的来源；被调函数为 inline 时一并登记其形参来源，供展开时改写闭包键
    SymTypeId resolveCallReturnSymType(const SymCallSite& site, HirExpr& call, SymTypeId rawReturnSym, bool hasMultipleCands);
    // typeArgs 为被调函数自身形参在当前环境中的来源；所属类型的形参由接收者给出
    void recordInlineOrigin(HirExpr& call, SymTypeId recvSym, const std::vector<SymTypeId>& typeArgs);
    SymTypeId resolveCtorSymType(const SymCallSite& site, const std::vector<HirCallArgInit>& callArgs, const std::string& declMangle);
    SymTypeId deriveFallbackSymType(const HirExpr& expr);
    SymTypeId symTypeWithVarBoxOrSam(TypeId tid, SymTypeId valOrIfaceSym);
    TypeId symTypeToTypeId(SymTypeId sid, SymDeclId ownerDecl, const std::vector<TypeId>& ownerRawArgs, const SourceLoc& loc, const std::string& file);
    void fillFuncLogicalKeysFromSym(HirFunction& hf, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym, bool skipEnv = false);
    void fillClosureLogicalKeysFromSym(HirFunction& hf, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym, SymTypeId closureTypeSym);
    void fillCaptureIdentityLogicalKeys(HirCaptureIdentity& cid, const CaptureOrigin& origin);
    SymTypeParamScope makeSymParamScope(const void* decl, const std::vector<AstTypeParam>& typeParams, const std::vector<AstWhereConstraint>& whereConstraints, const std::string& file, bool isOwner,
                                        const std::vector<bool>* isErased = nullptr, const std::vector<TypeId>* concreteArgs = nullptr);
    SymTypeParamScope makeTypeSymParamScope(const AstTypeDecl& decl, const std::string& file, bool isOwner, TypeId ownerCanon = INVALID_TYPE_ID);
    SymTypeParamScope makeFuncSymParamScope(const AstFuncDecl& decl, const std::string& file, const HirFunction* hirFn = nullptr);
    // 泛型类型声明自成环境；非泛型声明（含局部类型）沿用当前环境
    SymEnvironment enterOwnerSymEnvironment(const AstTypeDecl* decl, const std::string& file, TypeId ownerCanon = INVALID_TYPE_ID);
    // 声明级共享泛型体类型关系判定：在存在擦除形参的环境中检测仅靠具体实例巧合通过的流转
    bool hasErasedSymParamInScope() const;
    void markCurrentBodyUnproven();
    bool isSymProvablyNullable(SymTypeId sym) const;
    SymTypeId unfoldNonErasedSymParam(SymTypeId sym);
    bool symTypesEqual(SymTypeId a, SymTypeId b);
    bool isSymSubtype(SymTypeId actual, SymTypeId expected);
    bool isSymSubtypeImpl(SymTypeId actual, SymTypeId expected, std::unordered_set<SymTypeId>& visiting);
    void checkSymAssignRelation(SymTypeId actualSym, SymTypeId expectedSym, TypeId actualType = INVALID_TYPE_ID, TypeId expectedType = INVALID_TYPE_ID);
    void checkExprSymRelation(const HirExpr& expr, SymTypeId expectedSym, TypeId expectedType = INVALID_TYPE_ID);
    SymTypeId makeOwnerSelfSymType(TypeId canonTid, const AstTypeDecl& decl);
    void populateSymBindingsForView(StructMeta& vmeta, TypeId canonTid, TypeId viewTid, const AstTypeDecl& decl, const std::vector<TypeId>& rawArgs, const std::string& file);
    std::string computeFuncExportSymbolKey(const FuncSig& sig) const;
    uint64_t computeFuncSigHash(const FuncSig& sig) const;
    uint64_t hashAccessContract(const AccessContract& contract, uint64_t seed) const;
    uint64_t computeTypeLayoutHash(const HirModule& mod, TypeId tid) const;
    uint64_t computeTypeLayoutHashImpl(const HirModule& mod, TypeId tid, std::unordered_set<TypeId>& visited, bool includeLogicalKey = true) const;
    void recordImportedBodyContract(const std::string& depMod, const std::string& bodyKey, uint64_t hash);
    uint64_t overloadFingerprint(const AstFuncDecl& decl, bool normalizeParams = false) const;
    void registerGenericOverload(std::vector<GenericFuncTemplate>& overloads, GenericFuncTemplate entry);
    std::string genericFunctionKey(const std::string& prefix, const AstFuncDecl& decl) const;
    std::string genericFunctionOwner(TypeId owner) const;
    std::string genericMethodKey(const GenericTypeTemplate& type, const AstFuncDecl& method);
    std::unordered_set<const AstFuncDecl*> m_importGenericFunctions;
    void recordImportedTypeContract(TypeId tid);
    void collectUsedImportedTypes(const HirModule& mod);
    void materializeSharedGenericExports(HirModule& mod);
    void materializeSharedFunctions(const std::vector<ModuleFileInput>& files, HirModule& mod);

    struct SharingPlan {
        std::unordered_set<std::string> proven;
        std::unordered_map<std::string, uint64_t> equality;
        std::unordered_map<const AstTypeDecl*, uint64_t> sharedEqualityMasks;
        std::unordered_map<std::string, std::unordered_map<const AstFuncDecl*, size_t>> memberResults;
        std::unordered_set<const AstTypeDecl*> invalidShared;
        std::unordered_map<std::string, size_t> inferredParameter;
    };
    SharingPlan m_plan;
    bool m_proof = false;
    bool m_templatesOnly = false;
    bool m_planned = false;
    void ensureSharingPlan();
    struct FunctionRequest {
        GenericFuncTemplate tmpl;
        std::vector<TypeId> args;
        uint32_t id;
    };
    struct TypeRequest {
        GenericTypeTemplate tmpl;
        std::vector<TypeId> args;
        TypeId id;
    };
    std::vector<FunctionRequest> m_functionRequests;
    std::vector<TypeRequest> m_typeRequests;
    std::string instanceKey(const void* decl, const std::vector<TypeId>& args, TypeId owner = INVALID_TYPE_ID) const;
    void planSharing(const std::vector<ModuleFileInput>& files, bool usesSuspend, bool compare = true);
    void compareInstances(HirModule& scratch, SharingPlan& plan);
    bool m_probingShared = false;
    std::vector<SharedGenericVerifyProbe> m_sharedVerifyProbes;
    TypeId resolveLogicalTypeSignature(const std::string& sig, const std::string& preferFile = "");
    void runSharedGenericVerifyProbes(HirModule& mod);
    HirTimings* m_timings = nullptr;
    void checkDeclarations(const std::vector<ModuleFileInput>& files, HirModule& mod);
    void synthesizeModuleAccessors(HirModule& mod);
    void prepareTemplates(HirModule& mod);
    void prepareLogical(const std::vector<ModuleFileInput>& files, LogicalProgram& program, bool contractsOnly = false, bool indexOnly = false);
    void projectExpressionFacts(LogicalFunction& fn, const LogicalProgram& program, const AstExpr* root = nullptr);
    std::vector<ModuleFileInput> m_contractInputs;

    std::unique_ptr<LogicalProgram> m_semantics;
    std::unordered_map<const AstExpr*, CheckedBinding> m_facts;
    std::unordered_map<const AstExpr*, std::vector<std::pair<uint32_t, const AstExpr*>>> m_usedDefaults;
    void encodeDefaults(const AstExpr& expr, const std::function<void(uint64_t)>& append);
    // 依赖默认值的隔离绑定需求在检查期收集；导入契约只按最终展开的代码登记
    std::unordered_set<const AstExpr*> m_defaultUses;
    // 在隔离检查中只转交与实例无关的默认值挂起越界，实际依赖仍由调用点登记
    std::optional<DiagnosticEngine> m_defaultDiagnostics;
    std::vector<Diagnostic> m_declarationErrors;
    void reportDefaultBoundary(size_t start);
    static bool hasDefault(const AstFuncDecl& decl);
    static bool needsFunctionInspection(const AstFuncDecl& decl);
    static bool needsMemberInspection(const AstTypeDecl& decl);
    bool hasLocalDefault() const;
    std::unordered_map<std::string, const AstExpr*> m_importDefaults;
    std::string defaultContractKey(const FuncSig& sig, size_t slot);
    std::string interfaceDefaultKey(TypeId iface, const InterfaceMethodSig& method, size_t slot) const;
    std::string genericTypeContractKey(const AstTypeDecl& decl) const;
    // 源码调用、插件构造调用与隐藏参数的提供调用共用同一套依赖准备与契约登记
    struct PendingSharedGenericCall {
        uint32_t calleeFuncId = INVALID_LIR_ID;
        TypeId sharedCanonType = INVALID_TYPE_ID;
        std::string moduleName;
        std::string templateKey;
        std::vector<std::string> logicalTypeArgs;
        const AstFuncDecl* astDecl = nullptr;
        const AstTypeDecl* typeDecl = nullptr;
    };
    std::vector<PendingSharedGenericCall> m_pendingSharedGenericCalls;
    void prepareCallee(uint32_t id);
    void prepareDeferredCallees(HirModule& mod);
    void recordExpansionContracts(HirModule& mod);
    uint64_t defaultFingerprint(const AstExpr& expr);
    uint64_t calleeFingerprint(const LogicalProgram& program, const LogicalFunction& fn);
    std::unordered_map<const AstExpr*, std::string> m_globalFacts;
    std::unordered_map<std::string, const AstFuncDecl*> m_importFunctions;
    std::unordered_map<std::string, const AstTypeDecl*> m_importTypes;
    template <class D> void deferBody(const std::string& module, const std::string& key, const D& decl) {
        if (m_suppressImportRecording || module.empty() || module == m_moduleName)
            return;
        if constexpr (std::is_same_v<D, AstFuncDecl>)
            m_importFunctions[module + "|" + key] = &decl;
        else
            m_importTypes[module + "|" + key] = &decl;
    }
    std::vector<uint32_t> visibleFunctions(const std::string& name, const FileScope* scope) const;
    uint64_t expressionBinding(const AstExpr& expr);
    const LogicalProgram& semanticIndex();
    const LogicalFunction* semanticFunction(const AstFuncDecl& decl);
    std::unordered_set<const AstFuncDecl*> m_encoding;

    std::unordered_map<const AstFuncDecl*, uint64_t> m_bodyHashes;
    std::unordered_map<const AstTypeDecl*, uint64_t> m_typeBodyHashes;
    uint64_t bodyFingerprint(const AstFuncDecl& decl);
    uint64_t bodyFingerprint(const AstTypeDecl& decl);
    void checkLogicalInput(const std::vector<ModuleFileInput>& files, HirModule& mod);
    void finishHir(HirModule& mod, HirTimings* timings);
    std::unique_ptr<HirExpr> checkLogicalBody(const AstFuncDecl& decl, TypeId expected);
    const LogicalProgram* m_logical = nullptr;
    void resolveInstanceOwners(HirModule& mod);

    std::unique_ptr<HirExpr> buildVarargListExpr(TypeId elemType, const std::vector<AstCallArgView>& varargViews, const SourceLoc& callLoc, SymTypeId declaredElemSym);

    std::string m_moduleName;
    std::string m_sourceFile;
    std::string m_currentFile;
    bool m_isRootNamespace = true;
    DiagnosticEngine& m_diag;
    TypeTable m_types;

    std::vector<FileScope> m_fileScopes;
    std::unordered_map<std::string, uint32_t> m_filePathToId;
    std::unordered_map<std::string, bool> m_depIsApi;
    std::vector<std::string> m_depModuleOrder;
    std::unordered_map<std::string, std::vector<TypeId>> m_typesByShortName;
    std::unordered_map<std::string, std::vector<std::string>> m_globalKeysByShortName;
    std::unordered_map<std::string, uint64_t> m_recordedBodyContracts;
    std::unordered_set<TypeId> m_recordedImportedTypes;
    bool m_suppressPrelude = false;

    AstModule m_preludeAst;
    std::vector<const AstGlobalVarDecl*> m_allGlobals;
    std::vector<const AstTypeDecl*> m_allTypes;
    std::vector<const AstFuncDecl*> m_allFuncs;
    std::vector<const AstTypeAliasDecl*> m_allTypeAliases;
    std::vector<std::string> m_globalFiles;
    std::vector<std::string> m_typeFiles;
    std::vector<std::string> m_funcFiles;
    std::vector<std::string> m_typeAliasFiles;
    std::unordered_map<std::string, std::vector<TypeAliasInfo>> m_typeAliases;
    std::unordered_map<std::string, std::vector<GenericTypeTemplate>> m_genericTypes;
    // 嵌套声明按定义文件和完整所有者路径登记，外层模板不必物化。
    std::unordered_map<std::string, std::unordered_map<std::string, const AstTypeDecl*>> m_typePaths;
    int matchTypePath(const FileScope* fs, const std::string& path, const std::string& file, const std::string& query) const;
    std::unordered_map<std::string, std::vector<GenericFuncTemplate>> m_genericFuncs;
    std::unordered_map<std::string, std::vector<GenericFuncTemplate>> m_genericExtFuncs;
    std::unordered_map<std::string, TypeId> m_genericTypeInstCache;
    std::unordered_set<TypeId> m_usedGenericInstTypes;
    std::unordered_map<std::string, uint32_t> m_genericFuncInstCache;
    std::vector<GenericTypeArgScope> m_typeParamStack;
    std::vector<PendingGenericTypeBody> m_pendingGenericTypeBodies;
    std::vector<PendingGenericFuncBody> m_pendingGenericFuncBodies;
    size_t m_genericExpansionError = 0;
    bool checkGenericExpansion(const std::vector<TypeId>& args, size_t rootBytes, const SourceLoc& loc, const std::string& file);
    bool m_inGenericInstantiation = false;
    bool m_suppressImportRecording = false;
    bool m_topLevelFuncsRegistered = false;
    std::unordered_map<TypeId, TypeId> m_autoBoxedClasses;
    std::unordered_map<std::string, TypeId> m_boundInterfaceCache;
    std::unordered_map<TypeId, AnnotationClassMeta> m_annotationClasses;
    std::unordered_map<std::string, std::vector<uint32_t>> m_extFuncs;
    std::unordered_map<std::string, std::vector<ExtensionPropMeta>> m_extProps;

    std::unordered_map<std::string, GlobalInfo> m_globals;
    std::unordered_set<const AstStructFieldDecl*> m_constFieldEvalStack;
    std::unordered_map<std::string, std::vector<uint32_t>> m_funcOverloads;
    // 解析递归实参可能注册 SAM、泛型实例和内建，已绑定签名的引用在追加时保持稳定
    std::deque<FuncSig> m_funcSigs;
    std::vector<bool> m_funcChecked;
    // 延迟推断返回类型会提交整个函数体，不能随实参试探一起回滚诊断
    size_t m_checkedFunctionErrors = 0;

    std::unordered_map<std::string, TypeId> m_typeByName;
    std::unordered_map<TypeId, StructMeta> m_structs;
    std::unordered_map<TypeId, InterfaceMeta> m_interfaces;
    std::vector<TypeId> m_typeOrder;
    struct SealedEdge {
        const AstTypeDecl* child = nullptr;
        std::vector<SymTypeId> args;
        std::string key;
    };
    std::unordered_map<const AstTypeDecl*, std::vector<SealedEdge>> m_sealedChildren;
    std::unordered_map<const AstTypeDecl*, uint64_t> m_sealedHashes;
    std::vector<TypeId> m_ifaceOrder;
    std::vector<std::unique_ptr<AstTypeDecl>> m_ownedAnonDecls;

    std::vector<std::unique_ptr<LocalFuncInfo>> m_localFuncs;
    std::unordered_map<TypeId, TypeId> m_varBoxClasses;
    std::unordered_map<TypeId, SamWrapperInfo> m_samWrappers;
    // 生成的 SAM 和委托桥承接接口槽的隐藏参数，但不是声明体的实例
    std::unordered_map<uint32_t, const AstFuncDecl*> m_dispatchBridges;
    uint32_t m_nextLambdaId = 1;
    uint32_t m_nextBoxClassId = 1;
    uint32_t m_nextSamClassId = 1;
    uint32_t m_nextLocalTypeUniqueId = 1;
    uint32_t m_nextLoopId = 1;

    HirModule* m_hirMod = nullptr;
    FuncCheckState m_state;
};

} // namespace yk
