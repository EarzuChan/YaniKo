#pragma once

#include "common/diagnostic.hpp"
#include "common/types.hpp"
#include "frontend/ast.hpp"

#include <cstdint>
#include <memory>
#include <string>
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

struct HirCallArgInit {
    uint32_t paramIndex = 0;
    std::unique_ptr<HirExpr> value;
    bool isDefault = false;
};

struct HirLValueStep {
    enum class Kind : uint8_t {
        Field,
        Index
    };
    Kind kind = Kind::Field;
    SourceLoc loc;
    uint32_t fieldIndex = 0;
    std::unique_ptr<HirExpr> indexExpr;
    TypeId resultType = INVALID_TYPE_ID;
};

struct HirLValue {
    enum class RootKind : uint8_t {
        Local,
        Global,
        This
    };
    RootKind rootKind = RootKind::Local;
    SourceLoc loc;
    uint32_t rootId = 0;
    TypeId rootType = INVALID_TYPE_ID;
    std::vector<HirLValueStep> steps;
};

struct HirWhenCondition {
    enum class Kind : uint8_t {
        Expr,
        InRange,
        NotInRange
    };
    Kind kind = Kind::Expr;
    SourceLoc loc;
    std::unique_ptr<HirExpr> expr;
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

struct HirExpr {
    enum class Kind : uint8_t {
        IntLit,
        FloatLit,
        BoolLit,
        CharLit,
        StringLit,
        StringTemplate,
        UnitLit,
        LocalRef,
        GlobalRef,
        ParamRef,
        CallArgParamRef,
        ThisRef,
        FieldAccess,
        IndexAccess,
        Unary,
        IntInv,
        Binary,
        NumCast,
        CharFromInt,
        CharCode,
        StringLen,
        StringTrimIndent,
        Panic,
        ToString,
        HashCode,
        Equals,
        Call,
        MethodCall,
        LocalFuncCall,
        StructConstruct,
        DataCopyCall,
        ArrayInitLambda,
        ArrayInitList,
        If,
        When,
        Block,
        Return,
        Break,
        Continue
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

    // 成员/下标访问
    std::unique_ptr<HirExpr> object;
    std::unique_ptr<HirExpr> indexExpr;
    uint32_t fieldIndex = 0;

    // 一元 / 二元
    UnaryOp unaryOp = UnaryOp::Plus;
    std::unique_ptr<HirExpr> operand;
    HirBinaryOp binaryOp = HirBinaryOp::Add;
    std::unique_ptr<HirExpr> lhs;
    std::unique_ptr<HirExpr> rhs;

    // 函数/构造/方法调用
    std::vector<HirCallArgInit> callArgs;
    bool isMutatingCall = false;
    HirLValue mutatingLValue;

    // InlineArray 初始化
    uint32_t arrayIdxLocalId = 0;
    std::unique_ptr<HirExpr> arrayInitBody;
    std::vector<std::unique_ptr<HirExpr>> arrayElems;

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

    // Return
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
    TypeId varType = INVALID_TYPE_ID;
    std::string varName;
    std::unique_ptr<HirExpr> value;
    std::vector<HirDestructureBinding> destructureItems;

    // Assign / IncDec
    AssignOp assignOp = AssignOp::Assign;
    bool isIncrement = true;
    HirLValue lvalue;

    // Loops (While / DoWhile / For)
    uint32_t loopId = 0;
    std::unique_ptr<HirExpr> cond;
    std::unique_ptr<HirExpr> body;
    bool forIsDestructure = false;
    TypeId forElemType = INVALID_TYPE_ID;
    std::unique_ptr<HirExpr> iterable;

    // LocalFunc
    std::unique_ptr<HirFunction> localFunc;

    // Expr
    std::unique_ptr<HirExpr> expr;
};

struct HirGlobalVar {
    uint32_t id = 0;
    SourceLoc loc;
    bool isVal = true;
    bool isConst = false;
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    std::unique_ptr<HirExpr> initExpr;
};

struct HirParam {
    uint32_t id = 0;
    SourceLoc loc;
    std::string name;
    TypeId type = INVALID_TYPE_ID;
};

struct HirFunction {
    uint32_t id = 0;
    SourceLoc loc;
    std::string sourceFile;
    std::string name;
    std::vector<HirParam> params;
    TypeId returnType = INVALID_TYPE_ID;
    bool isExprBody = false;
    bool isPrelude = false;
    bool isBuiltin = false;
    bool isNative = false;
    std::string nativeName;
    bool isStructMethod = false;
    bool isMutating = false;
    bool isCtor = false;
    TypeId ownerStructType = INVALID_TYPE_ID;
    std::vector<HirCapture> captures;
    std::unique_ptr<HirExpr> body;
    uint32_t localCount = 0;
};

struct HirModule {
    std::string moduleName;
    std::string sourceFile;
    TypeTable types;
    std::vector<HirGlobalVar> globals;
    std::vector<HirFunction> functions;
};

} // namespace yk
