#pragma once

#include "common/diagnostic.hpp"
#include "frontend/ast.hpp"
#include "frontend/hir.hpp"
#include "frontend/hir_logical.hpp"

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
        bool guaranteedTrue = false;
        bool guaranteedFalse = false;
    };

    bool checkNoValueCycles(TypeId startId, SourceLoc errLoc, std::vector<TypeId>& stack);
    TypeId commonBranchType(TypeId a, TypeId b);
    void resolveSealedHierarchy();
    bool checkStaticTypeRelation(TypeId lhs, TypeId rhs, int32_t enumVariantOrdinal = -1) const;
    bool isTypeSubtypeOfOrEqual(TypeId sub, TypeId sup) const;
    bool isNullableSafeOpTarget(TypeId t) const;
    ConditionFacts extractConditionFacts(const HirExpr* cond, const SmartCastEnv& baseEnv);
    void applyFactToEnv(SmartCastEnv& env, const SmartCastKey& key, const SmartCastFact& fact);
    std::unique_ptr<HirExpr> wrapWithSmartCastIfNeeded(std::unique_ptr<HirExpr> expr, const SmartCastEnv& env, int32_t* outVariantOrdinal = nullptr);
    void collectAssignedLocalsInStmt(const AstStmt* stmt, std::vector<uint32_t>& outLocals) const;
    void collectAssignedLocalsInExpr(const AstExpr* expr, std::vector<uint32_t>& outLocals) const;
    bool tryBuildSmartCastKey(const HirExpr* expr, SmartCastKey& outKey, bool& outIsMutableRoot) const;
    std::unique_ptr<HirExpr> coerceExprToType(std::unique_ptr<HirExpr> expr, TypeId targetType, SourceLoc loc, const char* contextMsg);
    bool resolveTypeOrEnumVariant(const AstTypeName& tn, TypeId subjectType, const std::string& file, TypeId& outType, int32_t& outVariantOrd, bool& outResolvedAsVariant);
    bool isSealedSubtreeCovered(TypeId ifaceId, const std::unordered_map<TypeId, bool>& matchedTypes) const;
    SmartCastEnv intersectEnvs(const SmartCastEnv& a, const SmartCastEnv& b) const;
    bool stmtContainsBreakOrContinue(const AstStmt* stmt) const;
    bool exprContainsBreakOrContinue(const AstExpr* expr) const;
    std::unique_ptr<HirExpr> checkMemberAccessOnExpr(const SourceLoc& loc, const std::string& name, std::unique_ptr<HirExpr> objHir);
    std::unique_ptr<HirExpr> checkCallOnMemberExpr(const AstExpr& expr, std::unique_ptr<HirExpr> recv, const std::string& mName, const AstExpr* rawRecvAst, TypeId expectedType);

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
        std::unordered_map<std::string, SymTypeId> symTypeParamBindings;
        size_t captureTailCount = 0;
        TypeId returnType = INVALID_TYPE_ID;
        SymTypeId returnSymType = INVALID_SYM_TYPE_ID;
        SymTypeId ownerSymType = INVALID_SYM_TYPE_ID;
        bool returnTypeKnown = false;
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
    };

    struct PropMeta {
        std::string name;
        SourceLoc loc;
        AstVisibility visibility = AstVisibility::Internal;
        AstVisibility setterVisibility = AstVisibility::Internal;
        bool isPublishedApi = false;
        bool isVal = true;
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
        TypeId declaringInterface = INVALID_TYPE_ID;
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

    struct ExtensionPropMeta {
        std::string name;
        SourceLoc loc;
        std::string sourceFile;
        AstVisibility visibility = AstVisibility::Internal;
        AstVisibility setterVisibility = AstVisibility::Internal;
        bool isPublishedApi = false;
        bool isVal = true;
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
        struct ClassDelegateInfo {
            TypeId ifaceType = INVALID_TYPE_ID;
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
        std::unordered_map<uint32_t, TypeId> logicalMethodRetTypes;
        std::unordered_map<uint32_t, std::vector<TypeId>> logicalMethodParamTypes;
        std::unordered_map<uint32_t, std::vector<TypeId>> logicalEnumVariantFieldTypes;
        std::unordered_map<std::string, TypeId> typeParamBindings;
        std::unordered_map<std::string, SymTypeId> symTypeParamBindings;
        std::vector<SymTypeId> fieldSymTypes;
        std::vector<std::vector<SymTypeId>> enumVariantFieldSymTypes;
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
        TypeId returnType = INVALID_TYPE_ID;
        uint32_t slotIdx = 0;
        bool isOverride = false;
        bool isOperator = false;
        bool isInfix = false;
        bool hasDefault = false;
        uint32_t defaultFuncId = INVALID_LIR_ID;
        const AstFuncDecl* astDecl = nullptr;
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
    };

    struct GenericTypeArgScope {
        std::unordered_map<std::string, TypeId> bindings;
    };
    GenericTypeArgScope interfaceTypeScope(TypeId id) const;

    struct SymTypeParamScope {
        std::unordered_map<std::string, SymTypeId> bindings;
        std::unordered_map<std::string, TypeId> declBounds;
        std::unordered_map<std::string, std::string> declFiles;
        std::unordered_map<std::string, std::vector<const AstTypeName*>> declBoundAsts;
        std::unordered_map<std::string, bool> isOwnerParam;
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
        std::unordered_map<std::string, SymTypeId> symTypeParamBindings;
        std::unordered_map<std::string, TypeId> symDeclBounds;
        std::unordered_map<std::string, std::string> symDeclFiles;
        std::unordered_map<std::string, std::vector<const AstTypeName*>> symDeclBoundAsts;
    };

    struct PendingGenericFuncBody {
        uint32_t funcId = INVALID_LIR_ID;
        std::unordered_map<std::string, TypeId> typeParamBindings;
        std::unordered_map<std::string, SymTypeId> symTypeParamBindings;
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
        bool hasDefault = false;
        uint32_t defaultFuncId = INVALID_LIR_ID;
        std::vector<uint32_t> inheritedDefaults;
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
        std::unordered_map<std::string, SymTypeId> symTypeParamBindings;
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

    struct LocalFuncInfo {
        uint32_t id = 0;
        std::string name;
        std::vector<std::string> paramNames;
        std::vector<TypeId> paramTypes;
        std::vector<SymTypeId> paramSymTypes;
        std::vector<const AstExpr*> paramDefaults;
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
        uint32_t nextLocalId = 1;
        std::vector<ActiveLambdaCapture> captures;
        std::unordered_map<uint64_t, uint32_t> outerKeyToFieldIdx;
        std::vector<HirExpr*> labeledReturnExprs;
        std::vector<TypeId> labeledReturnTypes;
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
    };

    struct FuncCheckState {
        SmartCastEnv smartCasts;
        uint32_t syntheticLocalNextId = 1000000u;
        std::vector<std::unordered_map<std::string, LocalBinding>> scopes;
        std::vector<std::unordered_map<std::string, std::vector<uint32_t>>> localFuncScopes;
        std::vector<std::unordered_map<std::string, TypeId>> localTypeScopes;
        uint32_t nextLocalId = 0;
        TypeId currentReturnType = INVALID_TYPE_ID;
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
        std::unordered_set<const void*> boxedVarDecls;
        std::vector<LoopCtx> loops;
        int deferDepth = 0;
        std::vector<size_t> deferLoopBases;
        // 纯结构词法路径（不含兄弟出现序号），配合屏障内同名同路径声明计数与 AMBIG_CAPTURE 标志判定跨版本唯一性
        std::vector<std::string> lexicalPathStack;
        uint32_t declScopeToken = 0u;
        uint32_t nextDeclScopeToken = 1u;
        std::unordered_map<std::string, uint32_t> allDeclCounts;
        std::vector<TypeId> createdLocalTypes;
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
    void collectExprCaptureOrigins(const HirExpr* expr, std::vector<CaptureOrigin>& outOrigins) const;

    void diagError(const std::string& file, const SourceLoc& loc, std::string msg);

    // 只以源节点关联本轮检查。跨检查器仅传递已展开、与类型表无关的逻辑身份。
    std::unordered_map<const AstTypeName*, std::string> m_typeFacts;
    std::unordered_map<TypeId, std::string> m_parameterKeys;
    std::string typeSignature(TypeId tid, bool logical) const;
    std::string logicalSignature(TypeId tid) const {
        return typeSignature(tid, true);
    }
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
    std::unique_ptr<HirExpr> tryResolveGenericFuncCall(const AstExpr& expr, const std::string& name, const std::vector<AstCallArgView>& argViews, TypeId expectedType);
    std::unique_ptr<HirExpr> tryResolveGenericExtCall(const AstExpr& expr, std::unique_ptr<HirExpr>& recv, const std::string& mName, const std::vector<AstCallArgView>& argViews, const AstExpr* rawRecvAst, TypeId expectedType);
    std::unique_ptr<HirExpr> tryResolveGenericMethodCall(const AstExpr& expr, TypeId recvType, std::unique_ptr<HirExpr>& recv, const std::string& mName, const std::vector<AstCallArgView>& argViews, const AstExpr* rawRecvAst,
                                                         TypeId expectedType, const EnclosingThisCtx* implicitThisCtx = nullptr);
    std::unique_ptr<HirExpr> resolveGenericMethodRefExpr(const AstExpr& expr, TypeId recvType, std::unique_ptr<HirExpr>* recvHirPtr, const StructMeta& meta, const std::string& mName, bool isUnbound, const std::vector<TypeId>& expParams,
                                                         TypeId expRet, bool hasFnExp, TypeId expectedType);
    std::unique_ptr<HirExpr> tryResolveGenericTypeCtorCall(const AstExpr& expr, const std::string& typeName, const std::vector<AstCallArgView>& argViews, TypeId expectedType);
    std::unique_ptr<HirExpr> tryResolveGenericEnumVariantCall(const AstExpr& expr, const std::string& enumName, const std::string& varName, const std::vector<AstCallArgView>& argViews, TypeId expectedType);
    bool canInferSharedGenericTargetFromStatic(TypeId lhsType, TypeId targetType) const;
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
        bool isMemberExt = false;
        size_t dispatchThisIdx = 0;
        uint32_t funcId = INVALID_LIR_ID;
    };
    void checkExtensionPropBodies(HirModule& mod);
    ExtPropMatch lookupExtensionProp(TypeId recvType, const std::string& propName, const SourceLoc& loc);
    ExtFuncMatch resolveExtensionCall(TypeId recvType, const std::string& fnName, const std::vector<AstCallArgView>& args, const SourceLoc& loc);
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

    std::unique_ptr<HirExpr> checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);
    std::unique_ptr<HirExpr> checkExprImpl(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);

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
    YK_NOINLINE std::unique_ptr<HirExpr> checkUnaryExpr(const AstExpr& expr, TypeId expectedType);
    YK_NOINLINE std::unique_ptr<HirExpr> checkNullAssertExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkPropagateExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkTypeCheckExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkTypeCastExpr(const AstExpr& expr);
    YK_NOINLINE std::unique_ptr<HirExpr> checkBinaryExpr(const AstExpr& expr, TypeId expectedType);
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
    std::unique_ptr<HirExpr> buildArrayAllocHir(TypeId arrTid, std::unique_ptr<HirExpr> sizeHir, const SourceLoc& loc);
    std::unique_ptr<HirExpr> buildCompactArrayFromElems(TypeId elemType, const std::vector<AstCallArgView>& views, bool returnArrayType, const SourceLoc& callLoc);
    std::unique_ptr<HirExpr> checkZeroedCall(const AstExpr& expr, TypeId expectedType);
    bool isZeroInitializableType(TypeId tid, const std::string& callerFile, std::string* outReason = nullptr, std::unordered_set<TypeId>* visiting = nullptr) const;
    static bool isPureZeroInitExpr(const HirExpr* expr);
    static bool astTypeUsesUnwrappedTypeParam(const AstTypeName& tn, const std::unordered_set<std::string>& tparams, std::string& outParam);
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
    bool isWritableLValue(const AstExpr& expr, std::string& outErrReason);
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
    bool isWhenHirExhaustive(const HirExpr& expr) const;

    int matchOverload(const std::vector<uint32_t>& candidates, const std::vector<AstCallArgView>& callArgs, const std::vector<TypeId>* precheckedArgTypes, uint32_t& outMatchedId, std::vector<uint32_t>& outEvalOrderParamIdx,
                      const SourceLoc& callLoc, const std::string& funcDisplayName, const StructMeta* ownerMeta = nullptr);
    const InterfaceMethodSig* matchInterfaceMethodOverload(const std::vector<const InterfaceMethodSig*>& candidates, const std::vector<AstCallArgView>& callArgs, const SourceLoc& callLoc, const std::string& funcDisplayName);
    bool checkLiteralFitsType(const AstExpr& litExpr, TypeId targetType, uint64_t& outBits, std::string& outErr);
    int scoreLiteralSpecificity(const AstExpr& expr, TypeId candidateParamType) const;
    std::vector<HirCallArgInit> checkAndOrderCallArgs(const std::vector<AstCallArgView>& callArgs, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, const std::vector<const AstExpr*>& paramDefaults,
                                                      size_t paramOffset, const std::vector<ExternalParamMode>* externalParamModes = nullptr, const FuncSig* inlineCalleeSig = nullptr);
    std::vector<AstCallArgView> buildCallArgViews(const std::vector<AstCallArg>& callArgs, const AstExpr* trailingLambda, const std::string& implicitLabel) const;
    bool canMatchLambdaOrFuncRef(const AstExpr& argAst, TypeId expectedType, int& outMatchScore) const;
    std::unique_ptr<HirExpr> checkDefaultExprImpl(const AstExpr& expr, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, size_t maxParamIdx);

    void collectBoxedVarDeclsForFunc(const AstFuncDecl& astFunc);
    void collectBoxedVarDeclsForExpr(const AstExpr* expr);
    void collectBoxedVarDeclsForTypeBody(const AstTypeDecl& st, bool includeInit, const AstExpr* extraExpr = nullptr, const std::vector<AstParam>* extraParams = nullptr);
    TypeId getOrCreateVarBoxClass(TypeId valueType);
    const SamWrapperInfo* getOrCreateSamWrapper(TypeId ifaceType);
    bool extractFunInterfaceMethodSig(TypeId ifaceType, InterfaceMethodSig& outSig) const;
    TypeId unwrapFunExpected(TypeId expectedType) const;
    bool checkTypeCheckAndCastTargetAllowed(TypeId targetType, const SourceLoc& loc, const char* op) const;
    std::unique_ptr<HirExpr> wrapSamLambdaOrFuncRef(TypeId samIfaceType, const AstExpr& argAst, const SourceLoc& loc, const std::string& implicitLabel);
    YK_NOINLINE std::unique_ptr<HirExpr> checkLambdaExpr(const AstExpr& expr, TypeId expectedType, const std::string& implicitLabel, bool isInlineLambda = false, bool isCrossinline = false,
                                                         const std::vector<TypeId>* overrideParamTypes = nullptr, bool overrideIsRecvFn = false);
    YK_NOINLINE std::unique_ptr<HirExpr> checkFuncRefExpr(const AstExpr& expr, TypeId expectedType);
    std::unique_ptr<HirExpr> checkClosureCall(const AstExpr& expr, std::unique_ptr<HirExpr> calleeHir, const std::vector<AstCallArgView>& args);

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
    std::unique_ptr<HirExpr> makeConstValExpr(const ConstVal& cv, const SourceLoc& loc) const;
    uint64_t computeConstValHash(const ConstVal& cv) const;
    void recordDepConstContract(const std::string& ownerModule, const std::string& contractKey, const ConstVal& cv, const std::string& useFile);
    bool lookupBoundaryConstant(const std::string& typeName, const std::string& memberName, ConstVal& outVal) const;
    uint32_t nextLoopId();

    bool exprAlwaysDiverges(const HirExpr& expr) const;
    bool stmtAlwaysDiverges(const HirStmt& stmt) const;

    // 多文件 / 多模块 / 命名空间 / 可见性 / 契约指纹辅助（typechecker_modules.cpp）
    const FileScope* currentFileScope() const;
    const FileScope* fileScopeByPath(const std::string& path) const;
    bool isModuleApiDep(const std::string& modName) const;
    int matchSymbolInFileScope(const FileScope* cur, const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, bool isPublishedApi, const std::string& queryName) const;
    int matchSymbolInCurrentFile(const std::string& symName, const std::string& ownerModule, const std::string& ownerNs, uint32_t ownerFileId, AstVisibility vis, bool isPublishedApi, const std::string& queryName) const;
    TypeAliasInfo* lookupTypeAliasInfo(const std::string& queryName, const std::string& file = "");
    const TypeAliasInfo* lookupTypeAliasInfo(const std::string& queryName, const std::string& file = "") const;
    const GenericTypeTemplate* lookupGenericTypeTemplate(const std::string& queryName, const std::string& file = "") const;
    bool canPreMaterializeSharedGeneric(const GenericTypeTemplate& gt) const;
    void checkPrivateDepLeak(const std::string& targetOwnerModule, const std::string& symbolName, const SourceLoc& loc, const std::string& file);
    void checkTypePrivateDepLeak(TypeId tid, const SourceLoc& loc, const std::string& file);
    void checkSignatureVisibility(TypeId tid, AstVisibility declVis, bool declPublishedApi, const SourceLoc& loc, const std::string& file);
    void checkNativeTypeVisibility(TypeId tid, const SourceLoc& loc, const std::string& file);
    void checkNativeFlowAdmission(TypeId tid, bool hostToScript, const SourceLoc& loc, const std::string& file);
    bool nativeFlowViolation(TypeId tid, bool hostToScript, int depth, std::unordered_set<uint64_t>& visited, std::string& outReason) const;
    bool isRuntimeProvableTypeArg(TypeId tid) const;
    bool isPublicHostContractNominalType(TypeId tid) const;
    void checkGenericTemplatesForPrivateDepLeaks();
    std::string canonicalTypeSigString(TypeId tid) const;
    std::string logicalTypeContractKey(TypeId tid, bool stripPriv) const;
    HirModule::GenericDeclLogicalKeys buildGenericDeclLogicalKeys(TypeId canon) const;
    // 正式类型检查期间直接维护的声明级逻辑类型表与辅助方法（替代 DeclKeyTrialCtx 试检）
    SymTypeTable m_symTypes;
    std::vector<SymTypeParamScope> m_symTypeParamStack;
    bool m_symTypeActive = false;
    mutable std::unordered_map<const AstTypeAliasDecl*, SymTypeId> m_symTypeAliasCache;
    std::unordered_map<TypeId, std::vector<std::string>> m_typeCaptureDeclCountKeys;
    std::unordered_map<TypeId, std::vector<uint32_t>> m_typeCaptureDeclCounts;
    SymTypeId concreteSym(TypeId tid);
    SymTypeId resolveSymTypeName(const AstTypeName& tn, const std::string& file);
    SymTypeId resolveSymTypeNameImpl(const AstTypeName& tn, const std::string& file, const std::unordered_map<std::string, SymTypeId>& aliasBindings, std::unordered_set<const AstTypeAliasDecl*>& activeAliases);
    SymTypeId lookupSymTypeParam(const std::string& name, TypeId* outBound = nullptr, std::string* outFile = nullptr, const std::vector<const AstTypeName*>** outBoundAsts = nullptr) const;
    std::string formatSymType(SymTypeId id, bool forFuncSig) const;
    SymTypeId commonBranchSymType(SymTypeId sa, SymTypeId sb, TypeId concreteCommon);
    bool isAnyArgSymParamDependent(const std::vector<SymTypeId>& argSyms) const;
    bool canSymArgOverlapParam(SymTypeId argSym, TypeId expectedParamType) const;
    void unifySymTypeName(const AstTypeName& pattern, SymTypeId actualSym, const std::string& file, const std::unordered_set<std::string>& paramSet, std::unordered_map<std::string, SymTypeId>& inferred,
                          std::unordered_set<const AstTypeAliasDecl*>& activeAliases, std::unordered_set<SymTypeId>& visiting);
    bool tryInferGenericSymArgs(const std::vector<AstTypeParam>& tps, const AstTypeName* receiverAst, SymTypeId actualRecvSym, const std::vector<AstParam>& params, const std::vector<SymTypeId>& argSyms, const AstTypeName* retAst,
                                SymTypeId expectedRetSym, const std::vector<SymTypeId>& explicitSymArgs, const std::string& file, std::vector<SymTypeId>& outArgs);
    bool extractOwnerSymArgs(SymTypeId ownerSym, TypeId declaringOwnerCanon, std::vector<SymTypeId>& outArgs);
    SymTypeId substituteOwnerSymType(SymTypeId memberSym, SymTypeId ownerSym, TypeId declaringOwnerCanon = INVALID_TYPE_ID);
    SymTypeId resolveCallReturnSymType(const std::vector<AstTypeParam>& tps, const AstTypeName* receiverAst, SymTypeId actualRecvSym, const std::vector<AstParam>& params, const std::vector<SymTypeId>& argSyms, const AstTypeName* retAst,
                                       SymTypeId expectedRetSym, const std::vector<AstTypeName>& explicitTypeArgs, const std::vector<TypeId>& inferredConcreteArgs, SymTypeId ownerSym, TypeId declaringOwnerCanon, SymTypeId rawReturnSym,
                                       bool hasMultipleCands, TypeId concreteFallbackRet, const std::string& tmplFile);
    SymTypeId deriveFallbackSymType(const HirExpr& expr);
    SymTypeId symTypeWithVarBoxOrSam(TypeId tid, SymTypeId valOrIfaceSym);
    TypeId symTypeToTypeId(SymTypeId sid, const std::vector<TypeId>& ownerRawArgs, const std::vector<TypeId>& funcRawArgs, const SourceLoc& loc, const std::string& file);
    void fillFuncLogicalKeysFromSym(HirFunction& hf, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym, bool skipEnv = false);
    void fillClosureLogicalKeysFromSym(HirFunction& hf, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym, SymTypeId closureTypeSym);
    void fillCaptureIdentityLogicalKeys(HirCaptureIdentity& cid, const CaptureOrigin& origin);
    SymTypeParamScope makeTypeSymParamScope(const AstTypeDecl& decl, const std::string& file, bool isOwner);
    SymTypeParamScope makeFuncSymParamScope(const AstFuncDecl& decl, const std::string& file);
    SymTypeId makeOwnerSelfSymType(TypeId canonTid, const AstTypeDecl& decl);
    void populateSymBindingsForView(StructMeta& vmeta, TypeId canonTid, TypeId viewTid, const AstTypeDecl& decl, const std::vector<TypeId>& rawArgs, const std::string& file);
    std::string computeFuncExportSymbolKey(const FuncSig& sig) const;
    uint64_t computeFuncSigHash(const FuncSig& sig) const;
    uint64_t computeTypeLayoutHash(TypeId tid) const;
    uint64_t computeTypeLayoutHashImpl(TypeId tid, std::unordered_set<TypeId>& visited, bool includeLogicalKey = true) const;
    void recordImportedBodyContract(const std::string& depMod, const std::string& bodyKey, uint64_t hash);
    uint64_t overloadFingerprint(const AstFuncDecl& decl) const;
    std::string genericFunctionKey(const std::string& prefix, const AstFuncDecl& decl) const;
    std::unordered_map<const AstFuncDecl*, std::unordered_set<std::string>> m_importGenericFunctions;
    void recordImportedTypeContract(TypeId tid);
    void collectUsedImportedTypes(const HirModule& mod);
    void materializeSharedGenericExports(HirModule& mod);
    void materializeSharedFunctions(const std::vector<ModuleFileInput>& files, HirModule& mod);

    struct SharingPlan {
        std::unordered_set<std::string> proven;
        std::unordered_map<std::string, uint64_t> equality;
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
    void planSharing(const std::vector<ModuleFileInput>& files, bool compare = true);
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
    void prepareLogicalDependencies(HirModule& mod);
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

    std::unique_ptr<HirExpr> buildVarargListExpr(TypeId elemType, const std::vector<AstCallArgView>& varargViews, const SourceLoc& callLoc);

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
    std::vector<FuncSig> m_funcSigs;
    std::vector<bool> m_funcChecked;

    std::unordered_map<std::string, TypeId> m_typeByName;
    std::unordered_map<TypeId, StructMeta> m_structs;
    std::unordered_map<TypeId, InterfaceMeta> m_interfaces;
    std::vector<TypeId> m_typeOrder;
    std::vector<TypeId> m_ifaceOrder;
    std::vector<std::unique_ptr<AstTypeDecl>> m_ownedAnonDecls;

    std::vector<std::unique_ptr<LocalFuncInfo>> m_localFuncs;
    std::unordered_map<TypeId, TypeId> m_varBoxClasses;
    std::unordered_map<TypeId, SamWrapperInfo> m_samWrappers;
    uint32_t m_nextLocalFuncId = 0;
    uint32_t m_nextLambdaId = 1;
    uint32_t m_nextBoxClassId = 1;
    uint32_t m_nextSamClassId = 1;
    uint32_t m_nextLocalTypeUniqueId = 1;
    uint32_t m_nextLoopId = 1;

    HirModule* m_hirMod = nullptr;
    FuncCheckState m_state;
};

} // namespace yk
