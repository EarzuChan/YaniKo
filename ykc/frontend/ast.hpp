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
    Lt,
    Le,
    Gt,
    Ge,
    Eq,
    Neq,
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

struct AstTypeName {
    SourceLoc loc;
    std::string name;
};

struct AstExpr {
    enum class Kind : uint8_t {
        IntLit,
        BoolLit,
        Ident,
        Unary,
        Binary,
        Call,
        If,
        Block,
        Return,
        Break,
        Continue
    };

    Kind kind = Kind::IntLit;
    SourceLoc loc;

    // IntLit
    uint64_t intMagnitude = 0;
    bool hasNegSign = false;
    IntSuffix intSuffix = IntSuffix::None;
    bool intOverflow = false;

    // BoolLit
    bool boolValue = false;

    // Ident / Call callee
    std::string name;

    // Unary
    UnaryOp unaryOp = UnaryOp::Plus;
    std::unique_ptr<AstExpr> operand;

    // Binary
    BinaryOp binaryOp = BinaryOp::Add;
    std::unique_ptr<AstExpr> lhs;
    std::unique_ptr<AstExpr> rhs;

    // Call
    std::vector<std::unique_ptr<AstExpr>> args;

    // If
    std::unique_ptr<AstExpr> cond;
    std::unique_ptr<AstExpr> thenBranch;
    std::unique_ptr<AstExpr> elseBranch;

    // Block
    std::vector<std::unique_ptr<AstStmt>> stmts;
    std::unique_ptr<AstExpr> tailExpr;

    // Return
    std::unique_ptr<AstExpr> returnValue;
};

struct AstStmt {
    enum class Kind : uint8_t {
        VarDecl,
        Assign,
        While,
        Expr
    };

    Kind kind = Kind::Expr;
    SourceLoc loc;

    // VarDecl
    bool isVal = true;
    std::string varName;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
    std::unique_ptr<AstExpr> initExpr;

    // Assign
    AssignOp assignOp = AssignOp::Assign;
    std::unique_ptr<AstExpr> target;
    std::unique_ptr<AstExpr> value;

    // While
    std::unique_ptr<AstExpr> cond;
    std::unique_ptr<AstExpr> body;

    // Expr
    std::unique_ptr<AstExpr> expr;
};

struct AstParam {
    SourceLoc loc;
    std::string name;
    AstTypeName type;
};

struct AstFuncDecl {
    SourceLoc loc;
    std::string name;
    std::vector<AstParam> params;
    bool hasReturnType = false;
    AstTypeName returnType;
    bool isExprBody = false;
    std::unique_ptr<AstExpr> body;
};

struct AstGlobalVarDecl {
    SourceLoc loc;
    bool isVal = true;
    std::string name;
    bool hasTypeAnnot = false;
    AstTypeName typeAnnot;
    std::unique_ptr<AstExpr> initExpr;
};

struct AstModule {
    std::vector<AstGlobalVarDecl> globals;
    std::vector<AstFuncDecl> functions;
    // 记录声明先后顺序，供初始化与检查保持顺序
    enum class DeclKind : uint8_t {
        Global,
        Func
    };
    struct DeclRef {
        DeclKind kind;
        size_t index;
    };
    std::vector<DeclRef> declOrder;
};

} // namespace yk
