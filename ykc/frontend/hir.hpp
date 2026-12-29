#pragma once

#include "common/diagnostic.hpp"
#include "common/types.hpp"
#include "frontend/ast.hpp"
#include "frontend/sym_type.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace yk {

struct HirExpr;
struct HirStmt;
struct HirFunction;

// 左值和语句在降级时才发出协议调用，隐藏实参仍是调用者作用域中的普通 HIR 表达式
enum class HirImplicitCall : uint8_t {
    DelegateGet,
    DelegateSet,
    Get,
    Set,
    Component,
    Operator,
    ListSize,
    ListGet,
    Iterator,
    HasNext,
    Next
};

struct HirImplicitArg {
    HirImplicitCall kind;
    size_t index;
    uint32_t slot; // 含接收者的物理下标
    std::unique_ptr<HirExpr> value;
};

struct HirImplicitCaller {
    std::unique_ptr<std::vector<HirImplicitArg>> implicitArgs;

    const HirImplicitArg* implicitArg(HirImplicitCall kind, size_t index = 0) const {
        if (implicitArgs)
            for (const auto& arg : *implicitArgs)
                if (arg.kind == kind && arg.index == index)
                    return &arg;
        return nullptr;
    }
};

enum class HirBinaryOp : uint8_t {
    Mul,
    Div,
    Rem,
    Add,
    Sub,
    Lt,
    Le,
    Gt,
    Ge,
    Eq,
    Neq,
    And,
    Or,
    BitAnd,
    BitOr,
    BitXor,
    Shl,
    Shr,
    Ushr,
    StringConcat,
    CharAddInt,
    CharSubInt,
    CharSubChar,
    RangeTo,
    RangeUntil,
    RangeDownTo,
    RangeStep,
    RangeIn,
    RangeNotIn
};

struct HirLValueStep {
    enum class Kind : uint8_t {
        Field,
        ClassField,
        PropAccessor,
        Index,
        OperatorIndex,
        RawArrayIndex
    };
    Kind kind = Kind::Field;
    SourceLoc loc;
    uint32_t fieldIndex = 0;
    uint32_t getterFuncId = INVALID_LIR_ID;
    uint32_t setterFuncId = INVALID_LIR_ID;
    bool isVirtual = false;
    uint64_t vcallIfaceHash = 0;
    uint64_t getterIfaceHash = 0; // 读写方法可能分别继承自不同接口
    uint32_t getterSlotIdx = 0;
    uint32_t setterSlotIdx = 0;
    std::unique_ptr<HirExpr> indexExpr;
    std::vector<std::unique_ptr<HirExpr>> indexArgs;
    TypeId resultType = INVALID_TYPE_ID;
    TypeId setterResultType = INVALID_TYPE_ID;
};

struct HirLValue : HirImplicitCaller {
    enum class RootKind : uint8_t {
        Local,
        Global,
        This,
        Expr,
        DelegatedGlobal,
        DelegatedLocal
    };
    RootKind rootKind = RootKind::Local;
    bool storeOnly = false;
    SourceLoc loc;
    uint32_t rootId = 0;
    TypeId rootType = INVALID_TYPE_ID;
    uint32_t delegateGetFuncId = INVALID_LIR_ID;
    uint32_t delegateSetFuncId = INVALID_LIR_ID;
    bool delegateSetIsMutating = false;
    std::unique_ptr<HirExpr> rootExpr;
    std::vector<HirLValueStep> steps;

    TypeId typeAt(size_t depth) const {
        return depth == 0 ? rootType : steps.at(depth - 1).resultType;
    }

    TypeId leafType() const {
        return typeAt(steps.size());
    }

    SymTypeId symType = INVALID_SYM_TYPE_ID; // 所指位置的声明类型，仅在泛型声明内登记
};

// 默认实参的原声明，与运行时分派目标无关
struct HirInterfaceMethod {
    TypeId iface = INVALID_TYPE_ID;
    uint32_t slot = INVALID_LIR_ID;
    bool operator==(const HirInterfaceMethod&) const = default;
};

struct HirCallArgInit {
    uint32_t paramIndex = 0;
    std::unique_ptr<HirExpr> value;
    // 省略实参时保留声明中的槽号，包含接收器，不随接口分派和隐藏参数改写而移动
    std::optional<uint32_t> defaultSlot;
    HirInterfaceMethod defaultOrigin;
    bool isMutPtr = false;
    HirLValue mutPtrLValue;
};

struct HirWhenCondition {
    enum class Kind : uint8_t {
        Expr,
        InRange,
        NotInRange,
        IsType,
        NotIsType
    };
    Kind kind = Kind::Expr;
    SourceLoc loc;
    std::unique_ptr<HirExpr> expr;
    TypeId targetType = INVALID_TYPE_ID;
    SymTypeId targetSym = INVALID_SYM_TYPE_ID;
    int32_t enumVariantOrdinal = -1;
    int32_t witnessTypeParamIndex = -1;
    bool witnessSiteNullable = false;
};

struct HirWhenEntry {
    SourceLoc loc;
    bool isElse = false;
    std::vector<HirWhenCondition> conditions;
    std::unique_ptr<HirExpr> body;
};

struct HirDestructureBinding {
    SourceLoc loc;
    uint32_t varId = 0;
    TypeId varType = INVALID_TYPE_ID;
    std::string varName;
    bool isWildcard = false;
    uint32_t componentFuncId = INVALID_LIR_ID;
};

struct HirCapture {
    uint32_t outerVarId = 0;
    bool outerIsParam = false;
    TypeId type = INVALID_TYPE_ID;
    uint32_t innerParamIndex = 0;
};

// 捕获来源语义身份（热替换 B 匿名声明配对与捕获一致性校验）
struct HirCaptureIdentity {
    uint8_t sourceKind = 0; // 0=local, 1=param, 2=this
    uint8_t isBoxed = 0; // 0=val, 1=varbox
    uint32_t shadowRank = 0;
    // 同作用域屏障内共享 (varName, shadowRank, scopePath) 的声明总数，>1 表示仅凭结构路径无法唯一对应
    uint32_t scopeDeclCount = 1u;
    std::string varName;
    std::string scopePath;
    TypeId semanticType = INVALID_TYPE_ID;
    TypeId storageType = INVALID_TYPE_ID;
    // 正式类型检查期间直接保留的逻辑类型键，保留 #tp:O<i> / #tp:F<i> 来源
    std::string logicalSemanticTypeKey;
    std::string logicalStorageTypeKey;
    // 仅用于前端结束作用域前按声明总表回填 scopeDeclCount，不进入产物或指纹
    std::string transientDeclCountKey;
};

// 调用点保留规范化前的实参和已解析参数类型，实例编号仍指向共享实现。
inline TypeId canonicalArgument(const TypeTable& types, TypeId raw, bool isInline, const std::vector<bool>& runtime, size_t index) {
    return !isInline && !(index < runtime.size() && runtime[index]) && types.isReference(raw) ? types.anyRefType() : raw;
}

struct HirGenericArgBinding {
    int32_t callerTypeParamIndex = -1;
    bool derivedNullable = false;
    bool isCompound = false;
    bool requiresSpecialization = false;
    uint64_t mentionedCallerParamMask = 0;
    uint64_t mentionedOwnerParamMask = 0;
};

struct HirGenericCall {
    std::vector<TypeId> arguments;
    std::vector<TypeId> parameters;
    std::vector<HirGenericArgBinding> argBindings;
    // 经标准库分配共享数组时保留调用方的完整数组类型
    TypeId arrayType = INVALID_TYPE_ID;
};

// inline 调用点上，被调声明的形参在调用方环境中的逻辑键。展开后被调函数体内的闭包属于调用方，其键须据此改写，缺少来源的形参按未证处理
struct HirInlineOrigin {
    // 实参 X 在形参各种书写形式下的键
    struct ArgKey {
        std::string raw; // #tp:F<i>
        std::string nonNull; // #tp:F<i>!
        std::string nullChecked; // #tp:F<i>~
        std::string nullable; // #tp:F<i>?
        std::string nullableChecked; // #tp:F<i>?~
    };
    std::vector<ArgKey> ownerArgs;
    std::vector<ArgKey> funcArgs;
};

struct HirExpr {
    enum class Kind : uint8_t {
        IntLit,
        FloatLit,
        BoolLit,
        CharLit,
        StringLit,
        StringTemplate,
        UnitLit,
        NullLit,
        NullableWrap,
        NullableUnwrap,
        LocalRef,
        GlobalRef,
        ParamRef,
        CallArgParamRef,
        ThisRef,
        FieldAccess,
        ClassFieldAccess,
        PropGetCall,
        IndexAccess,
        Unary,
        IntInv,
        Binary,
        NumCast,
        CharFromInt,
        CharCode,
        StringLen,
        StringTrimIndent,
        FloatToBits,
        FloatFromBits,
        Panic,
        ToString,
        HashCode,
        Equals,
        AnyToString,
        AnyHashCode,
        AnyEquals,
        RefEq,
        RefNeq,
        Call,
        MethodCall,
        VirtualCall,
        LocalFuncCall,
        StructConstruct,
        ClassAlloc,
        GetSingleton,
        DataCopyCall,
        ZeroInit,
        ArrayInitLambda,
        ArrayInitList,
        If,
        When,
        Block,
        Return,
        Break,
        Continue,
        SafeCall,
        SafeMemberAccess,
        Elvis,
        NullAssert,
        Propagate,
        TypeCheck,
        TypeCast,
        LateinitCheck,
        SmartCastRef,
        EnumConstruct,
        EnumFieldAccess,
        EnumName,
        EnumOrdinal,
        ClosureCreate,
        ClosureCall,
        RawArrayAlloc,
        RawArrayLen,
        RawArrayGet,
        RawArrayCopy,
        RawArrayClear,
        InlineBlock,
        InlineReturn,
        TypeWitnessConst,
        TypeWitnessDeriveNullable,
        UncheckedRefCast,
        CallbackAlloc,
        // 成员调用的执行资格守卫（inline 成员展开后保留原调用的检查义务）：object 为接收者，stringValue 为成员显示名
        ObjGuard
    };

    Kind kind = Kind::IntLit;
    TypeId type = INVALID_TYPE_ID;
    // 仅在前端类型检查期间使用的声明级逻辑类型，保留形参来源与实例依赖标记
    SymTypeId symType = INVALID_SYM_TYPE_ID;
    SourceLoc loc;

    // 字面量负载
    uint64_t rawIntBits = 0;
    double floatValue = 0.0;
    bool isFloat32 = false;
    bool boolValue = false;
    uint32_t charValue = 0;
    std::string stringValue;

    // 模板字符串
    std::vector<std::string> templateParts;
    std::vector<std::unique_ptr<HirExpr>> templateExprs;

    // 引用与符号编号
    uint32_t symbolId = 0;

    // 成员/下标访问与虚分派槽位
    std::unique_ptr<HirExpr> object;
    std::unique_ptr<HirExpr> indexExpr;
    uint32_t fieldIndex = 0;
    uint64_t vcallIfaceHash = 0;
    uint32_t vcallSlotIdx = 0;
    bool isVirtualProp = false;

    // 三期：可空、类型检查/转换、lateinit 与 enum 载荷
    bool isNegatedCheck = false;
    bool isSafeCast = false;
    uint32_t safeTempLocalId = 0;
    uint32_t enumVariantIndex = 0;
    int32_t checkEnumVariantOrdinal = -1;
    TypeId castTargetType = INVALID_TYPE_ID;
    SymTypeId castTargetSym = INVALID_SYM_TYPE_ID;
    int32_t witnessTypeParamIndex = -1;
    bool witnessSiteNullable = false;
    std::unique_ptr<HirExpr> safeAction;
    std::unique_ptr<HirExpr> fallbackExpr;
    std::vector<std::unique_ptr<HirExpr>> enumPayloadArgs;
    std::string lateinitPropName;

    // 一元 / 二元
    UnaryOp unaryOp = UnaryOp::Plus;
    std::unique_ptr<HirExpr> operand;
    HirBinaryOp binaryOp = HirBinaryOp::Add;
    std::unique_ptr<HirExpr> lhs;
    std::unique_ptr<HirExpr> rhs;

    // 函数/构造/方法调用
    std::shared_ptr<const HirGenericCall> genericCall;
    std::shared_ptr<const HirInlineOrigin> inlineOrigin;
    // 展开和折叠删除原调用后仍保留来源，供挂起点沿控制流核对执行依赖
    std::vector<std::string> embeddedModules;
    // 正式决议后的逻辑实参，返回 Unit 时同样保留
    std::shared_ptr<const SymTypeSubst> bodySubst;
    std::vector<HirCallArgInit> callArgs;
    bool isMutatingCall = false;
    HirLValue mutatingLValue;
    // InlineBlock 在实参求值前绑定接收者，进入展开体时才登记需要的写回
    uint32_t inlineReceiverLocal = INVALID_LIR_ID;

    // InlineArray 初始化
    uint32_t arrayIdxLocalId = 0;
    std::unique_ptr<HirExpr> arrayInitBody;
    std::vector<std::unique_ptr<HirExpr>> arrayElems;

    // Closure / Capture 调用
    std::unique_ptr<HirFunction> closureFunc;
    TypeId closureEnvType = INVALID_TYPE_ID;
    std::vector<std::unique_ptr<HirExpr>> closureCaptureExprs;

    // If
    std::unique_ptr<HirExpr> cond;
    std::unique_ptr<HirExpr> thenBranch;
    std::unique_ptr<HirExpr> elseBranch;

    // When
    bool hasWhenSubject = false;
    bool hasWhenSubjectVal = false;
    uint32_t whenSubjectLocalId = 0;
    std::unique_ptr<HirExpr> whenSubject;
    std::vector<HirWhenEntry> whenEntries;

    // Block
    std::vector<std::unique_ptr<HirStmt>> stmts;
    std::unique_ptr<HirExpr> tailExpr;

    // Return / Propagate
    bool isNonLocalReturn = false;
    uint32_t propagateInlineTargetId = INVALID_LIR_ID;
    std::unique_ptr<HirExpr> returnValue;
};

struct HirStmt : HirImplicitCaller {
    enum class Kind : uint8_t {
        VarDecl,
        DestructureDecl,
        Assign,
        IncDec,
        While,
        DoWhile,
        For,
        Defer,
        LocalFunc,
        Expr
    };

    Kind kind = Kind::Expr;
    SourceLoc loc;

    // VarDecl / DestructureDecl
    uint32_t varId = 0;
    bool isVal = true;
    bool isLateinit = false;
    bool isCtorSelf = false;
    TypeId varType = INVALID_TYPE_ID;
    std::string varName;
    std::unique_ptr<HirExpr> value;
    std::vector<HirDestructureBinding> destructureItems;

    // Assign / IncDec
    AssignOp assignOp = AssignOp::Assign;
    bool isIncrement = true;
    HirLValue lvalue;
    uint32_t operatorFuncId = INVALID_LIR_ID;
    bool operatorIsVirtual = false;
    uint64_t operatorIfaceHash = 0;
    uint32_t operatorSlotIdx = 0;

    // 循环（While / DoWhile / For）
    uint32_t loopId = 0;
    std::unique_ptr<HirExpr> cond;
    std::unique_ptr<HirExpr> body;
    bool forIsDestructure = false;
    TypeId forElemType = INVALID_TYPE_ID;
    std::unique_ptr<HirExpr> iterable;
    bool forIsIndexedArray = false;
    bool forIsIndexedSlice = false;
    bool forIsIndexedList = false;
    uint32_t forListSizeGetterFn = INVALID_LIR_ID;
    uint32_t forListGetFn = INVALID_LIR_ID;
    bool forIsIterator = false;
    TypeId forIterObjType = INVALID_TYPE_ID;
    uint32_t forIteratorFn = INVALID_LIR_ID;
    bool forIteratorVirtual = false;
    uint64_t forIteratorIfaceHash = 0;
    uint32_t forIteratorSlotIdx = 0;
    uint32_t forHasNextFn = INVALID_LIR_ID;
    bool forHasNextVirtual = false;
    uint64_t forHasNextIfaceHash = 0;
    uint32_t forHasNextSlotIdx = 0;
    uint32_t forNextFn = INVALID_LIR_ID;
    bool forNextVirtual = false;
    uint64_t forNextIfaceHash = 0;
    uint32_t forNextSlotIdx = 0;
    bool forNextIsMutating = false;

    // LocalFunc
    std::unique_ptr<HirFunction> localFunc;

    // Expr
    std::unique_ptr<HirExpr> expr;
};

struct HirAnnotationArg {
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    uint64_t intBits = 0;
    double floatVal = 0.0;
    bool boolVal = false;
    uint32_t charVal = 0;
    std::string strVal;
    int32_t enumOrdinal = -1;
};

struct HirAnnotation {
    SourceLoc loc;
    TypeId annotationType = INVALID_TYPE_ID;
    std::string name;
    std::vector<HirAnnotationArg> args;
    std::string moduleName, namespaceName;
};

struct HirGlobalVar {
    uint32_t id = 0;
    SourceLoc loc;
    bool isVal = true;
    bool isConst = false;
    bool isLateinit = false;
    bool isNative = false;
    bool isPrivate = false;
    std::string nativeName;
    std::string ownerNamespace;
    std::string sourceFile;
    uint32_t explicitAlign = 0;
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    std::unique_ptr<HirExpr> initExpr;
    std::vector<HirAnnotation> annotations;
};

struct HirParam {
    enum class Kind : uint8_t {
        Value,
        Vararg,
        Context
    };
    uint32_t id = 0;
    SourceLoc loc;
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    ExternalParamMode externalMode = ExternalParamMode::Value;
    Kind kind = Kind::Value;
    std::vector<HirAnnotation> annotations;
};

// 隐藏类型见证参数槽契约：编码物理参数下标、对应的源逻辑类型参数位置及派生规则（B8-1 第 4 点）
struct HirWitnessSlot {
    uint32_t physicalParamIndex = 0;
    uint32_t logicalTypeParamIndex = 0;
    uint8_t derivationRule = 0;
};

struct HirFunction {
    uint32_t id = 0;
    SourceLoc loc;
    std::string sourceFile;
    std::string name;
    std::vector<HirParam> params;
    TypeId returnType = INVALID_TYPE_ID;
    std::string declarationModule;
    bool privateDependency = false;
    uint32_t templateId = INVALID_LIR_ID;
    uint32_t instanceRevision = 0;
    std::vector<bool> runtimeTypeRequired;
    std::vector<TypeId> canonicalArguments;
    std::vector<HirWitnessSlot> witnessSlots;
    std::unique_ptr<HirExpr> unexpandedBody;
    bool isExprBody = false;
    bool isInline = false;
    bool isSuspend = false;
    bool isPublishedApi = false;
    std::vector<bool> paramIsNoinline;
    std::vector<bool> paramIsCrossinline;
    bool isPrelude = false;
    bool isBuiltin = false;
    bool isNative = false;
    std::string nativeName;
    bool isExternal = false;
    std::string externalDll;
    std::string externalSymbol;
    std::vector<ExternalParamMode> externalParamModes;
    bool isStructMethod = false;
    bool isClassMethod = false;
    bool isMutating = false;
    bool isCtor = false;
    bool isSingletonInit = false;
    bool isClosureEntry = false;
    // 编译器为无自定义访问器的属性合成的访问器（宿主访问入口或接口桥接）：语义上是直接字段访问
    bool isFieldAccessor = false;
    bool isFunctionReference = false;
    bool isTestEntry = false;
    bool isPrivate = false;
    bool isExported = false;
    bool isImported = false;
    std::string ownerNamespace;
    std::string exportSymbolKey;
    std::string importModule;
    uint64_t sigHash = 0;
    TypeId ownerStructType = INVALID_TYPE_ID;
    std::vector<HirCapture> captures;
    std::vector<HirCaptureIdentity> captureIdentities;
    // 共享泛型函数/方法/闭包的逻辑签名键（不含隐藏见证参数；closure 跳过 __env）
    std::vector<std::string> logicalParamKeys;
    std::string logicalReturnKey;
    std::string logicalClosureTypeSigKey;
    // 共享泛型执行体内部存在仅因当前具体实例成立、无法从声明级约束证明的类型关系
    bool hasUnprovenBodyRelation = false;
    // 内联前已在本执行体的声明环境内消解全部传递要求，克隆到其他环境时不继承
    bool bodyRequirementsProven = false;
    uint32_t bodyProofId = INVALID_LIR_ID;
    uint64_t bodyRequirementHash = 0;
    std::vector<HirAnnotation> annotations;
    std::unique_ptr<HirExpr> body;
    uint32_t localCount = 0;

    // 跨挂起借用调用者的可变地址没有独立调用约定。仅允许在调用者内展开并按左值规则写回
    bool hasStandaloneEntry() const {
        return !isBuiltin && !(isMutating && isSuspend);
    }
};

struct HirSingleton {
    uint32_t id = 0;
    TypeId type = INVALID_TYPE_ID;
    std::string name;
    uint32_t initFuncId = INVALID_LIR_ID;
};

struct HirContractEntry {
    std::string moduleName;
    std::string key;
    uint64_t hash = 0;
};

// 1. 共享泛型调用依赖：下游仅经导入表调用上游导出的共享实现，不嵌入函数体，记录具体逻辑实参组合（B8-2）
struct HirSharedGenericCallDep {
    std::string moduleName;
    std::string templateKey;
    std::string exportSymbolKey;
    std::vector<std::string> logicalTypeArgs;
    uint64_t sigHash = 0;
    uint64_t bodyHash = 0;
};

// 2. 嵌入特化实现依赖：下游在本地生成了特化代码（值类型特化、引用绑定差异特化、复合见证回退特化或泛型类型特化）（B8-2）
struct HirSpecializedGenericDep {
    std::string moduleName;
    std::string templateKey;
    std::vector<std::string> logicalTypeArgs;
    uint64_t bodyHash = 0;
    bool isTypeSpecialization = false;
};

// 3. 嵌入展开体与编译期常量依赖：下游实际展开的 inline 函数体、实际省略实参的默认参数表达式及实际消费的 const val（B8-2）
struct HirEmbeddedBodyDep {
    enum class Kind : uint8_t {
        InlineFunc = 0,
        DefaultArg = 1,
        ConstVal = 2
    };
    Kind kind = Kind::InlineFunc;
    std::string moduleName;
    std::string contractKey;
    uint64_t hash = 0;
};

// 模板按源码声明去重。只有已检查的实例才有带类型的函数体。
struct HirTemplate {
    std::string name;
    std::string sourceFile;
    SourceLoc loc;
    std::vector<AstTypeParam> parameters;
    std::vector<AstWhereConstraint> constraints;
    std::vector<uint32_t> instances;
    bool dependency = false;
    bool published = false;
    bool typeDeclaration = false;
    uint32_t revision = 0;
    // 函数编号与类型编号属于不同编号空间。类型实例包含规范实例及其逻辑视图。
    std::vector<TypeId> typeInstances;
    std::string contractKey;
    std::string ownerModule;
    std::string ownerNamespace;
    std::vector<bool> paramNeedsRuntimeType;
    std::vector<bool> paramNeedsWitness;
};

// 局部声明与虚槽只有编号，调用时与定义时共享这份契约。内联复制函数体不分配新的声明身份
struct HirCallContract {
    bool isSuspend = false;
    uint32_t sourceArity = 0; // 接口分派含接收者
    TypeId contextType = INVALID_TYPE_ID;

    size_t argumentCount() const {
        return sourceArity + (contextType == INVALID_TYPE_ID ? 0u : 1u);
    }
};

enum class HirObjectProtocol : uint8_t {
    ToString,
    HashCode,
    Equals
};

bool isResultEnumType(const TypeTable& types, TypeId tid, TypeId& outOkType, TypeId& outErrType);

struct HirModule {
    bool usesSuspend = false;
    bool hasPluginContexts = false;
    std::string moduleName;
    std::string sourceFile;
    TypeTable types;
    std::unordered_map<uint64_t, std::vector<HirCallContract>> interfaceSlots;
    std::vector<HirCallContract> localContracts;
    // 静态协议按具体声明绑定，AnyRef 分派槽可以另有类型适配入口
    std::unordered_map<TypeId, std::array<uint32_t, 3>> objectProtocols;
    uint32_t protocolEntry(TypeId canonicalType, HirObjectProtocol protocol) const {
        auto it = objectProtocols.find(canonicalType);
        return it == objectProtocols.end() ? INVALID_LIR_ID : it->second[static_cast<size_t>(protocol)];
    }
    uint32_t protocolTarget(TypeId type, HirObjectProtocol protocol) const;
    uint32_t protocolTarget(const HirExpr& site, const TypeTable& table) const;
    uint32_t protocolTarget(const HirExpr& site) const {
        return protocolTarget(site, types);
    }

    // 引用容器与不改变接收者的 setter 是写回终点。内层改动不会再触发外层 setter
    bool stopsWriteback(const HirLValue& lv, size_t index, const TypeTable& table) const {
        const auto& step = lv.steps[index];
        const auto type = lv.typeAt(index);
        return (table.isValid(type) && table.isReference(type)) || (!step.isVirtual && step.setterFuncId < functions.size() && !functions[step.setterFuncId].isMutating);
    }

    const HirCallContract* dispatchSlot(uint64_t hash, uint32_t slot) const {
        auto it = interfaceSlots.find(hash);
        return it != interfaceSlots.end() && slot < it->second.size() ? &it->second[slot] : nullptr;
    }

    // 由已绑定的声明、接口槽或函数类型判定，调用节点不另存可漂移的能力位
    bool suspends(const HirExpr& call, const TypeTable& table) const {
        using E = HirExpr::Kind;
        switch (call.kind) {
        case E::Call:
        case E::MethodCall:
            return call.symbolId < functions.size() && functions[call.symbolId].isSuspend;
        case E::LocalFuncCall:
            return call.symbolId < localContracts.size() && localContracts[call.symbolId].isSuspend;
        case E::ClosureCall:
            return call.object && table.isValid(call.object->type) && table.get(call.object->type).isSuspend;
        case E::VirtualCall: {
            const auto* slot = dispatchSlot(call.vcallIfaceHash, call.vcallSlotIdx);
            return slot && slot->isSuspend;
        }
        default:
            return false;
        }
    }
    std::vector<HirTemplate> templates;
    std::vector<HirGlobalVar> globals;
    std::vector<HirFunction> functions;
    std::vector<HirSingleton> singletons;
    // 局部类型的成员在模块函数表中独立存放，保留声明处的局部函数可见域
    std::unordered_map<TypeId, std::vector<uint32_t>> localTypeFunctions;
    std::unordered_map<TypeId, std::vector<HirCapture>> localTypeCaptures;
    std::unordered_map<TypeId, std::vector<HirAnnotation>> typeAnnotations;
    std::vector<std::string> requiredDepModules;
    std::vector<HirContractEntry> exportedTypeContracts;
    std::vector<HirContractEntry> importedTypeContracts;
    std::vector<HirContractEntry> exportedBodyContracts;
    std::vector<HirContractEntry> importedBodyContracts;
    std::vector<HirSharedGenericCallDep> sharedGenericCallDeps;
    std::vector<HirSpecializedGenericDep> specializedGenericDeps;
    std::vector<HirEmbeddedBodyDep> embeddedBodyDeps;
    std::vector<HostTypeContract> hostTypeContracts;
    std::vector<HostValueArrayDesc> valueArrayDescs;
    std::vector<HostNativeReq> nativeRequirements;
    std::vector<HostExportFuncContract> hostExportFuncs;
    std::unordered_map<TypeId, TypeId> varBoxValueTypes;
    std::unordered_map<TypeId, TypeId> samWrapperIfaceTypes;
    std::unordered_map<TypeId, uint64_t> interfaceContractHashes;
    // 泛型规范声明的逻辑契约键（按声明位置编码被擦除的参数槽为 #param:<i>，不随具体引用实参漂移）
    struct GenericDeclLogicalKeys {
        std::vector<std::string> fieldKeys;
        std::vector<std::string> subFieldKeys;
        std::vector<std::vector<std::string>> enumVariantFieldKeys;
        std::vector<std::string> implementedIfaceKeys;
        std::vector<std::string> superIfaceKeys;
        std::vector<std::vector<std::string>> ifaceSlotParamKeys;
        std::vector<std::string> ifaceSlotRetKeys;
        // 拆分实例存在依赖具体擦除实参的推断字段时置位，须同时登记实例级 rep-inst: 表示契约
        bool needsInstanceRepKey = false;
        // 存在未知或缺失逻辑证据时置位，合法源码仍可冷装载，但热替换与同空间重装须保守拒绝
        bool hasUnprovenEvidence = false;
        bool complete = true;
    };
    std::unordered_map<TypeId, GenericDeclLogicalKeys> genericDeclLogicalKeys;
    // 拆分泛型实例及视图的逐字段逻辑类型（供每个实例生成独立的 rep-inst: 表示契约）
    std::unordered_map<TypeId, std::vector<TypeId>> genericInstLogicalFields;
    std::unordered_map<TypeId, std::vector<HirCaptureIdentity>> typeCaptureIdentities;
    std::unordered_map<TypeId, bool> typeIsPrivate;
};

} // namespace yk
