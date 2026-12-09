#pragma once

#include "common/diagnostic.hpp"
#include "frontend/ast.hpp"
#include "frontend/token.hpp"

#include <memory>
#include <vector>

namespace yk {

class Parser {
public:
    Parser(std::vector<Token> tokens, DiagnosticEngine& diag);

    AstModule parseModule();

private:
    const Token& peek(size_t ahead = 0) const;
    const Token& previous() const;
    bool isAtEnd() const;
    const Token& advance();
    bool check(TokenKind kind) const;
    bool match(TokenKind kind);
    void skipSeparators();
    bool expectSeparatorOrEnd(const char* context);
    void synchronizeTopLevel();
    void synchronizeStmt();
    bool expect(TokenKind kind, const char* message);
    std::string parseIdentifierName(const char* context);
    AstTypeName parseTypeName();

    void parseTopLevelDecl(AstModule& mod);
    AstGlobalVarDecl parseGlobalVarDecl(bool isVal);
    AstFuncDecl parseFuncDecl();

    std::unique_ptr<AstStmt> parseStmt();
    std::unique_ptr<AstStmt> parseVarDeclStmt(bool isVal);
    std::unique_ptr<AstStmt> parseWhileStmt();

    std::unique_ptr<AstExpr> parseExpr();
    std::unique_ptr<AstExpr> parsePrec(int minPrec);
    std::unique_ptr<AstExpr> parsePrefix();
    std::unique_ptr<AstExpr> parsePrimary();
    std::unique_ptr<AstExpr> parseIfExpr();
    std::unique_ptr<AstExpr> parseBlockExpr();
    std::unique_ptr<AstExpr> parseReturnExpr();

    static int binaryPrecedence(TokenKind kind, BinaryOp& outOp);

    std::vector<Token> m_tokens;
    DiagnosticEngine& m_diag;
    size_t m_pos = 0;
};

} // namespace yk
