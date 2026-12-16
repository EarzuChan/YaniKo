#pragma once

#include "common/diagnostic.hpp"
#include "common/types.hpp"
#include "frontend/ast.hpp"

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
    uint32_t getterSlotIdx = 0;
    uint32_t setterSlotIdx = 0;
    std::unique_ptr<HirExpr> indexExpr;
    std::vector<std::unique_ptr<HirExpr>> indexArgs;
    TypeId resultType = INVALID_TYPE_ID;
    TypeId setterResultType = INVALID_TYPE_ID;
};

struct HirLValue {
    enum class RootKind : uint8_t {
        Local,
        Global,
        This,
        Expr,
        DelegatedGlobal,
        DelegatedLocal
    };
    RootKind rootKind = RootKind::Local;
    SourceLoc loc;
    uint32_t rootId = 0;
    TypeId rootType = INVALID_TYPE_ID;
    uint32_t delegateGetFuncId = INVALID_LIR_ID;
    uint32_t delegateSetFuncId = INVALID_LIR_ID;
    bool delegateSetIsMutating = false;
    std::unique_ptr<HirExpr> rootExpr;
    std::vector<HirLValueStep> steps;
};

struct HirCallArgInit {
    uint32_t paramIndex = 0;
    std::unique_ptr<HirExpr> value;
    // 省略实参时保留声明中的槽号，包含接收器，不随接口分派和隐藏参数改写而移动
    std::optional<uint32_t> defaultSlot;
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
    int32_t enumVariantOrdinal = -1;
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
    uint32_t componentFuncId = 0;
};

struct HirCapture {
    uint32_t outerVarId = 0;
    bool outerIsParam = false;
    TypeId type = INVALID_TYPE_ID;
    uint32_t innerParamIndex = 0;
};

// 调用点保留规范化前的实参和已解析参数类型，实例编号仍指向共享实现。
inline TypeId canonicalArgument(const TypeTable& types, TypeId raw, bool isInline, const std::vector<bool>& runtime, size_t index) {
    return !isInline && !(index < runtime.size() && runtime[index]) && types.isReference(raw) ? types.anyRefType() : raw;
}

struct HirGenericCall {
    std::vector<TypeId> arguments;
    std::vector<TypeId> parameters;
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
        UncheckedRefCast
    };

    Kind kind = Kind::IntLit;
    TypeId type = INVALID_TYPE_ID;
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
    bool safeIsMutatingCall = false;
    uint32_t safeTempLocalId = 0;
    uint32_t enumVariantIndex = 0;
    int32_t checkEnumVariantOrdinal = -1;
    TypeId castTargetType = INVALID_TYPE_ID;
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
    std::vector<HirCallArgInit> callArgs;
    bool isMutatingCall = false;
    HirLValue mutatingLValue;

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

struct HirStmt {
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
    uint32_t explicitAlign = 0;
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    std::unique_ptr<HirExpr> initExpr;
    std::vector<HirAnnotation> annotations;
};

struct HirParam {
    uint32_t id = 0;
    SourceLoc loc;
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    ExternalParamMode externalMode = ExternalParamMode::Value;
    std::vector<HirAnnotation> annotations;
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
    std::unique_ptr<HirExpr> unexpandedBody;
    bool isExprBody = false;
    bool isInline = false;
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
    bool isFunctionReference = false;
    bool isExported = false;
    bool isImported = false;
    std::string ownerNamespace;
    std::string exportSymbolKey;
    std::string importModule;
    uint64_t sigHash = 0;
    TypeId ownerStructType = INVALID_TYPE_ID;
    std::vector<HirCapture> captures;
    std::vector<HirAnnotation> annotations;
    std::unique_ptr<HirExpr> body;
    uint32_t localCount = 0;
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
};

struct HirModule {
    std::string moduleName;
    std::string sourceFile;
    TypeTable types;
    std::unordered_map<uint64_t, size_t> interfaceSlotCounts;
    std::vector<HirTemplate> templates;
    std::vector<HirGlobalVar> globals;
    std::vector<HirFunction> functions;
    std::vector<HirSingleton> singletons;
    std::unordered_map<TypeId, std::vector<HirCapture>> localTypeCaptures;
    std::unordered_map<TypeId, std::vector<HirAnnotation>> typeAnnotations;
    std::vector<std::string> requiredDepModules;
    std::vector<HirContractEntry> exportedTypeContracts;
    std::vector<HirContractEntry> importedTypeContracts;
    std::vector<HirContractEntry> exportedBodyContracts;
    std::vector<HirContractEntry> importedBodyContracts;
};

} // namespace yk
