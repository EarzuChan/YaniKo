#pragma once

#include "common/diagnostic.hpp"
#include "frontend/ast.hpp"
#include "frontend/hir.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace yk {

class TypeChecker {
public:
    TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag);

    HirModule check(const AstModule& ast);

private:
    struct LocalBinding {
        uint32_t id = 0;
        bool isParam = false;
        bool isVal = true;
        TypeId type = INVALID_TYPE_ID;
    };

    struct GlobalInfo {
        uint32_t id = 0;
        bool isVal = true;
        TypeId type = INVALID_TYPE_ID;
        bool initialized = false;
        SourceLoc loc;
    };

    struct FuncSig {
        uint32_t id = 0;
        std::string name;
        std::vector<TypeId> paramTypes;
        TypeId returnType = INVALID_TYPE_ID;
        bool returnTypeKnown = false;
        bool checking = false;
        SourceLoc loc;
    };

    struct FuncCheckState {
        std::vector<std::unordered_map<std::string, LocalBinding>> scopes;
        uint32_t nextLocalId = 0;
        TypeId currentReturnType = INVALID_TYPE_ID;
        int loopDepth = 0;
        bool inGlobalInit = false;
    };

    TypeId resolveTypeName(const AstTypeName& tn);
    void collectDeclarations(const AstModule& ast, HirModule& mod);
    void checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, HirModule& mod);
    void checkFunction(const AstFuncDecl& astFunc, uint32_t funcId, HirModule& mod);

    std::unique_ptr<HirExpr> checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition);
    std::unique_ptr<HirExpr> checkBlock(const AstExpr& blockExpr, TypeId expectedType, bool isStmtPosition);
    std::unique_ptr<HirStmt> checkStmt(const AstStmt& stmt);

    void pushScope();
    void popScope();
    bool declareLocal(const std::string& name, LocalBinding binding, const SourceLoc& loc);
    const LocalBinding* lookupLocal(const std::string& name) const;
    const GlobalInfo* lookupGlobal(const std::string& name) const;

    static bool exprAlwaysDiverges(const HirExpr& expr);
    static bool stmtAlwaysDiverges(const HirStmt& stmt);

    std::string m_moduleName;
    std::string m_sourceFile;
    DiagnosticEngine& m_diag;
    TypeTable m_types;

    std::unordered_map<std::string, GlobalInfo> m_globals;
    std::unordered_map<std::string, std::vector<uint32_t>> m_funcOverloads;
    std::vector<FuncSig> m_funcSigs;
    const AstModule* m_ast = nullptr;
    HirModule* m_hirMod = nullptr;
    std::vector<size_t> m_funcAstIndex;
    std::vector<bool> m_funcChecked;

    FuncCheckState m_state;
};

} // namespace yk
