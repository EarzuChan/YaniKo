#pragma once

#include "common/diagnostic.hpp"
#include "frontend/token.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace yk {

struct AstExpr;
struct AstStmt;
struct AstFuncDecl;
struct AstTypeDecl;

enum class AstVisibility : uint8_t {
    Internal = 0,
    Public,
    Private
};

enum class UnaryOp : uint8_t {
    Plus,
    Minus,
    Not
};

enum class BinaryOp : uint8_t {
    Mul,
    Div,
    Rem,
    Add,
    Sub,
    RangeTo,
    RangeUntil,
    Infix,
    In,
    NotIn,
    Elvis,
    Lt,
    Le,
    Gt,
    Ge,
    Eq,
    Neq,
    RefEq,
    RefNeq,
    And,
    Or
};

enum class AssignOp : uint8_t {
    Assign,
    AddAssign,
    SubAssign,
    MulAssign,
    DivAssign,
    RemAssign
};

struct AstPrecomputedConst {
    enum class Kind : uint8_t {
        None = 0,
        Int,
        UInt,
        Float,
        Bool,
        Char,
        String
    };
    Kind kind = Kind::None;
    int64_t intVal = 0;
    uint64_t uintVal = 0;
    double floatVal = 0.0;
    bool boolVal = false;
    uint32_t charVal = 0;
    std::string strVal;
};

struct AstTypeName {
    SourceLoc loc;
    std::string name;
    std::vector<AstTypeName> typeArgs;
    std::shared_ptr<AstExpr> arrayLenExpr;
    bool isNullable = false;
    bool isFuncType = false;
    bool isSuspend = false;
    bool isReceiverFuncType = false;
    std::shared_ptr<AstTypeName> receiverType;
    std::vector<AstTypeName> funcParamTypes;
    std::shared_ptr<AstTypeName> funcReturnType;
    // .yklib 预计算逻辑类型签名（用于剥离初始化器后的隐式类型声明）
    std::string precomputedLogicalSig;
};

struct AstTypeParam {
    SourceLoc loc;
    std::string name;
    bool hasUpperBound = false;
    AstTypeName upperBound;
};

struct AstWhereConstraint {
    SourceLoc loc;
    std::string paramName;
    AstTypeName bound;
};

struct AstCallArg {
    SourceLoc loc;
    std::string name;
    bool isSpread = false;
    std::unique_ptr<AstExpr> value;
};

struct AstAnnotation {
    SourceLoc loc;
    std::string name;
    std::vector<AstCallArg> args;
};

struct AstDestructureItem {
    SourceLoc loc;
    std::string name;
    bool isWildcard = false;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
};

struct AstLambdaParam {
    SourceLoc loc;
    std::string name;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
    bool isDestructure = false;
    std::vector<AstDestructureItem> destructureItems;
};

struct AstWhenCondition {
    enum class Kind : uint8_t {
        Expr,
        InRange,
        NotInRange,
        IsType,
        NotIsType
    };
    Kind kind = Kind::Expr;
    SourceLoc loc;
    std::unique_ptr<AstExpr> expr;
    AstTypeName typeAnnot;
};

struct AstWhenEntry {
    SourceLoc loc;
    bool isElse = false;
    std::vector<AstWhenCondition> conditions;
    std::unique_ptr<AstExpr> body;
};

struct AstExpr {
    enum class Kind : uint8_t {
        IntLit,
        FloatLit,
        BoolLit,
        CharLit,
        StringLit,
        NullLit,
        StringTemplate,
        This,
        Ident,
        MemberAccess,
        SafeMemberAccess,
        IndexAccess,
        Unary,
        Binary,
        TypeCheck,
        TypeCast,
        NullAssert,
        Propagate,
        Call,
        If,
        When,
        Block,
        Return,
        Break,
        Continue,
        ObjectExpr,
        Lambda,
        FuncRef
    };

    Kind kind = Kind::IntLit;
    SourceLoc loc;

    // IntLit
    uint64_t intMagnitude = 0;
    bool hasNegSign = false;
    IntSuffix intSuffix = IntSuffix::None;
    bool intOverflow = false;

    // FloatLit
    double floatValue = 0.0;
    bool isFloat32 = false;
    bool floatOverflow = false;

    // BoolLit / CharLit / StringLit
    bool boolValue = false;
    uint32_t charValue = 0;
    std::string stringValue;

    // StringTemplate
    std::vector<std::string> templateParts;
    std::vector<std::unique_ptr<AstExpr>> templateExprs;

    // Ident / MemberAccess / Break / Continue 标签
    std::string name;

    // MemberAccess / IndexAccess
    std::unique_ptr<AstExpr> object;
    std::unique_ptr<AstExpr> indexExpr;
    std::vector<std::unique_ptr<AstExpr>> indexArgs;

    // Unary
    UnaryOp unaryOp = UnaryOp::Plus;
    std::unique_ptr<AstExpr> operand;

    // Binary / TypeCheck / TypeCast
    BinaryOp binaryOp = BinaryOp::Add;
    std::string infixName;
    std::unique_ptr<AstExpr> lhs;
    std::unique_ptr<AstExpr> rhs;
    bool isNegatedCheck = false;
    bool isSafeCast = false;
    AstTypeName targetType;

    // Call
    std::unique_ptr<AstExpr> callee;
    std::vector<AstTypeName> callTypeArgs;
    std::shared_ptr<AstExpr> callArrayLenExpr;
    std::vector<AstCallArg> callArgs;
    std::unique_ptr<AstExpr> trailingLambda;

    // Lambda / FuncRef
    std::string label;
    bool hasExplicitArrow = false;
    std::vector<AstLambdaParam> lambdaParams;
    std::unique_ptr<AstExpr> lambdaBody;
    bool hasQualifier = false;
    std::vector<AstTypeName> funcRefTypeArgs;

    // If
    std::unique_ptr<AstExpr> cond;
    std::unique_ptr<AstExpr> thenBranch;
    std::unique_ptr<AstExpr> elseBranch;

    // When
    bool hasWhenSubject = false;
    bool hasWhenSubjectVal = false;
    std::string whenSubjectValName;
    std::unique_ptr<AstExpr> whenSubject;
    std::vector<AstWhenEntry> whenEntries;

    // Block
    std::vector<std::unique_ptr<AstStmt>> stmts;
    std::unique_ptr<AstExpr> tailExpr;

    // Return
    std::string targetLabel;
    std::unique_ptr<AstExpr> returnValue;

    // ObjectExpr (匿名对象)
    std::unique_ptr<AstTypeDecl> objectDecl;
};

struct AstStmt {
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
        LocalType,
        Expr
    };

    Kind kind = Kind::Expr;
    SourceLoc loc;

    // VarDecl / DestructureDecl
    bool isVal = true;
    bool isLateinit = false;
    std::vector<AstAnnotation> annotations;
    std::string varName;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
    std::unique_ptr<AstExpr> initExpr;
    std::unique_ptr<AstExpr> delegateExpr;
    std::vector<AstDestructureItem> destructureItems;

    // Assign / IncDec
    AssignOp assignOp = AssignOp::Assign;
    bool isIncrement = true;
    bool isPrefixIncDec = false;
    std::unique_ptr<AstExpr> target;
    std::unique_ptr<AstExpr> value;

    // While / DoWhile / For
    std::string label;
    std::unique_ptr<AstExpr> cond;
    std::unique_ptr<AstExpr> body;
    bool forIsDestructure = false;
    std::unique_ptr<AstExpr> iterable;

    // LocalFunc / LocalType
    std::unique_ptr<AstFuncDecl> localFunc;
    std::unique_ptr<AstTypeDecl> localType;

    // Expr
    std::unique_ptr<AstExpr> expr;
};

struct AstParam {
    SourceLoc loc;
    std::string name;
    AstTypeName type;
    std::unique_ptr<AstExpr> defaultValue;
    bool hasValVar = false;
    bool isVal = true;
    bool isOverride = false;
    bool isNoinline = false;
    bool isCrossinline = false;
    bool isVararg = false;
    AstVisibility visibility = AstVisibility::Internal;
    std::vector<AstAnnotation> annotations;
};

struct AstFuncDecl {
    SourceLoc loc;
    std::string sourceFile;
    AstVisibility visibility = AstVisibility::Internal;
    bool isMutating = false;
    bool isOverride = false;
    bool isOperator = false;
    bool isInfix = false;
    bool isInline = false;
    bool isSuspend = false;
    bool isPrelude = false;
    bool isTestEntry = false;
    std::vector<AstAnnotation> annotations;
    std::vector<AstTypeParam> typeParams;
    std::vector<AstWhereConstraint> whereConstraints;
    bool hasReceiver = false;
    AstTypeName receiverType;
    std::string name;
    std::vector<AstParam> params;
    bool hasReturnType = false;
    AstTypeName returnType;
    bool isExprBody = false;
    std::unique_ptr<AstExpr> body;
    uint64_t bodyTokenHash = 0;
    // .yklib 无源码剥离元数据（保持 hasReturnType / returnType 原貌以确保签名指纹一致）
    std::string strippedInferredReturnSig;
    std::string strippedInferredReturnTypeName;
    bool hasStrippedDefaultBody = false;
    std::vector<uint8_t> precomputedForceSpecialize;
    std::vector<uint8_t> precomputedNeedsWitness;
};

struct AstPropertyAccessor {
    bool present = false;
    SourceLoc loc;
    bool hasExplicitVis = false;
    AstVisibility visibility = AstVisibility::Internal;
    std::string paramName;
    bool isExprBody = false;
    std::unique_ptr<AstExpr> body;
    uint64_t bodyTokenHash = 0;
    bool hasStrippedBody = false;
};

struct AstGlobalVarDecl {
    SourceLoc loc;
    AstVisibility visibility = AstVisibility::Internal;
    bool isVal = true;
    bool isConst = false;
    bool isLateinit = false;
    std::vector<AstAnnotation> annotations;
    std::vector<AstTypeParam> typeParams;
    std::vector<AstWhereConstraint> whereConstraints;
    bool hasReceiver = false;
    AstTypeName receiverType;
    std::string name;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
    std::unique_ptr<AstExpr> initExpr;
    std::unique_ptr<AstExpr> delegateExpr;
    AstPropertyAccessor getter;
    AstPropertyAccessor setter;
    AstPrecomputedConst precomputedConst;
};

struct AstTypeAliasDecl {
    SourceLoc loc;
    AstVisibility visibility = AstVisibility::Internal;
    std::vector<AstAnnotation> annotations;
    std::string name;
    std::vector<AstTypeParam> typeParams;
    AstTypeName targetType;
};

struct AstSecondaryCtor {
    SourceLoc loc;
    AstVisibility visibility = AstVisibility::Internal;
    std::vector<AstAnnotation> annotations;
    std::vector<AstParam> params;
    bool hasDelegateThis = false;
    std::vector<AstCallArg> delegateArgs;
    std::unique_ptr<AstExpr> body;
};

struct AstStructMemberItem {
    enum class Kind : uint8_t {
        Field,
        InitBlock
    };
    Kind kind = Kind::Field;
    size_t index = 0;
};

struct AstStructFieldDecl {
    SourceLoc loc;
    AstVisibility visibility = AstVisibility::Internal;
    bool isVal = true;
    bool isConst = false;
    bool isOverride = false;
    bool isLateinit = false;
    std::vector<AstAnnotation> annotations;
    bool hasReceiver = false;
    AstTypeName receiverType;
    std::string name;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
    std::unique_ptr<AstExpr> initExpr;
    std::unique_ptr<AstExpr> delegateExpr;
    AstPropertyAccessor getter;
    AstPropertyAccessor setter;
    AstPrecomputedConst precomputedConst;
    uint8_t precomputedBackingMode = 0; // 0 = 自动推断，1 = 无支持字段，2 = 有支持字段
    bool hasStrippedDefault = false;
    std::string strippedDelegateTypeSig;
};

struct AstEnumVariantDecl {
    SourceLoc loc;
    std::string name;
    bool hasParens = false;
    std::vector<AstParam> params;
};

enum class AstTypeDeclKind : uint8_t {
    Struct = 0,
    Class,
    Object,
    Companion,
    Interface,
    Enum
};

struct AstTypeDecl {
    AstTypeDeclKind kind = AstTypeDeclKind::Struct;
    SourceLoc loc;
    AstVisibility visibility = AstVisibility::Internal;
    bool isData = false;
    bool isSealed = false;
    bool isFunInterface = false;
    bool isAnnotation = false;
    bool isAnonymous = false;
    std::vector<AstAnnotation> annotations;
    std::string name;
    std::vector<AstTypeParam> typeParams;
    std::vector<AstWhereConstraint> whereConstraints;
    bool hasPrimaryCtor = false;
    std::vector<AstParam> primaryParams;
    std::vector<AstTypeName> superInterfaces;
    std::vector<std::unique_ptr<AstExpr>> superDelegates;
    std::vector<AstStructFieldDecl> bodyFields;
    std::vector<std::unique_ptr<AstExpr>> initBlocks;
    std::vector<AstStructMemberItem> initOrder;
    std::vector<AstSecondaryCtor> secondaryCtors;
    std::vector<AstEnumVariantDecl> enumVariants;
    std::vector<AstFuncDecl> methods;
    std::unique_ptr<AstTypeDecl> companion;
    std::vector<std::unique_ptr<AstTypeDecl>> nestedTypes;
    uint64_t bodyTokenHash = 0;
    bool hasStrippedInitBlock = false;
    bool hasHiddenSealedSubtype = false;
    uint64_t sealedHierarchyHash = 0;
    std::vector<uint8_t> hasStrippedSuperDelegates;
    std::vector<uint8_t> precomputedNeedsRuntimeType;
};

using AstStructDecl = AstTypeDecl;

struct AstImportDecl {
    SourceLoc loc;
    std::string path; // 如 "std.math.abs" 或 "std.math"（isWildcard == true 时）
    std::string alias; // 非空时表示 `import a.b.Sym as Alias`
    bool isWildcard = false;
};

struct AstModule {
    bool usesSuspend = false;
    bool hasNamespace = false;
    SourceLoc namespaceLoc;
    std::string namespaceName;
    std::vector<AstImportDecl> imports;
    std::vector<AstGlobalVarDecl> globals;
    std::vector<AstFuncDecl> functions;
    std::vector<AstTypeDecl> structs;
    std::vector<AstTypeAliasDecl> typeAliases;
    enum class DeclKind : uint8_t {
        Global,
        Func,
        Type,
        TypeAlias
    };
    struct DeclRef {
        DeclKind kind;
        size_t index;
    };
    std::vector<DeclRef> declOrder;
};

} // namespace yk
