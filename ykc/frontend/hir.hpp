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

struct HirExpr {
    enum class Kind : uint8_t {
        IntLit,
        BoolLit,
        LocalRef,
        GlobalRef,
        ParamRef,
        Unary,
        Binary,
        Call,
        BuiltinPrintlnInt,
        If,
        Block,
        Return,
        Break,
        Continue
    };

    Kind kind = Kind::IntLit;
    TypeId type = INVALID_TYPE_ID;
    SourceLoc loc;

    // IntLit / BoolLit
    int32_t intValue = 0;
    bool boolValue = false;

    // LocalRef / GlobalRef / ParamRef / Call
    uint32_t symbolId = 0;

    // Unary
    UnaryOp unaryOp = UnaryOp::Plus;
    std::unique_ptr<HirExpr> operand;

    // Binary
    BinaryOp binaryOp = BinaryOp::Add;
    std::unique_ptr<HirExpr> lhs;
    std::unique_ptr<HirExpr> rhs;

    // Call
    std::vector<std::unique_ptr<HirExpr>> args;

    // If
    std::unique_ptr<HirExpr> cond;
    std::unique_ptr<HirExpr> thenBranch;
    std::unique_ptr<HirExpr> elseBranch;

    // Block
    std::vector<std::unique_ptr<HirStmt>> stmts;
    std::unique_ptr<HirExpr> tailExpr;

    // Return
    std::unique_ptr<HirExpr> returnValue;
};

struct HirStmt {
    enum class Kind : uint8_t {
        VarDecl,
        AssignLocal,
        AssignGlobal,
        While,
        Expr
    };

    Kind kind = Kind::Expr;
    SourceLoc loc;

    // VarDecl / Assign
    uint32_t varId = 0;
    bool isVal = true;
    TypeId varType = INVALID_TYPE_ID;
    std::string varName;
    AssignOp assignOp = AssignOp::Assign;
    std::unique_ptr<HirExpr> value;

    // While
    std::unique_ptr<HirExpr> cond;
    std::unique_ptr<HirExpr> body;

    // Expr
    std::unique_ptr<HirExpr> expr;
};

struct HirGlobalVar {
    uint32_t id = 0;
    SourceLoc loc;
    bool isVal = true;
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
    std::string name;
    std::vector<HirParam> params;
    TypeId returnType = INVALID_TYPE_ID;
    bool isExprBody = false;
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
