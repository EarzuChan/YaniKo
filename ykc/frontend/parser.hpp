#pragma once

#include "common/diagnostic.hpp"
#include "frontend/ast.hpp"
#include "frontend/token.hpp"

#include <memory>
#include <vector>

namespace yk {

class Parser {
public:
    Parser(std::vector<Token> tokens, DiagnosticEngine& diag, bool allowPreludeBuiltins = false);

    AstModule parseModule();

private:
    bool m_usesSuspend = false;
    struct DeclModifiers {
        AstVisibility visibility = AstVisibility::Internal;
        bool hasExplicitVis = false;
        bool isConst = false;
        bool isData = false;
        bool isSealed = false;
        bool isOverride = false;
        bool isMutating = false;
        bool isOperator = false;
        bool isInfix = false;
        bool isInline = false;
        bool isSuspend = false;
        bool isLateinit = false;
        bool isAnnotation = false;
        std::vector<AstAnnotation> annotations;
    };

    const Token& peek(size_t ahead = 0) const;
    const Token& previous() const;
    bool isAtEnd() const;
    const Token& advance();
    bool check(TokenKind kind) const;
    bool match(TokenKind kind);
    bool checkSoftKeyword(const char* word) const;
    bool looksLikeLocalDecl() const;
    bool looksLikePropertyAccessor() const;
    void skipSeparators();
    bool expectSeparatorOrEnd(const char* context);
    void synchronizeTopLevel();
    void synchronizeStmt();
    bool expect(TokenKind kind, const char* message);
    std::string parseIdentifierName(const char* context);
    AstTypeName parseTypeName();
    void parseTypeParamList(std::vector<AstTypeParam>& out);
    void parseWhereClause(std::vector<AstWhereConstraint>& out);
    std::vector<AstAnnotation> parseAnnotations();
    DeclModifiers parseDeclModifiers();

    void parseTopLevelDecl(AstModule& mod);
    AstGlobalVarDecl parseGlobalVarDecl(bool isVal, DeclModifiers mods);
    AstTypeAliasDecl parseTypeAliasDecl(DeclModifiers mods);
    AstFuncDecl parseFuncDecl(DeclModifiers mods, bool expectTrailingSep = true, bool allowAbstract = false);
    bool tryParseDeclReceiver(bool forFunc, AstTypeName& outReceiver, std::string& outName);
    AstTypeDecl parseTypeDecl(AstTypeDeclKind kind, DeclModifiers mods, bool isFunInterface, bool isAnonymous, bool expectTrailingSep = true);
    void parseEnumBody(AstTypeDecl& td);
    void parseTypeBody(AstTypeDecl& td);
    void parsePropertyAccessors(const std::string& propName, AstVisibility propVis, bool isVal, AstPropertyAccessor& getter, AstPropertyAccessor& setter);
    void parseCallArgs(std::vector<AstCallArg>& outArgs);
    bool looksLikeLambdaParamHeader() const;
    std::unique_ptr<AstExpr> parseLambdaExpr(std::string label);
    void parseBlockBodyInto(AstExpr& block);

    std::unique_ptr<AstStmt> parseStmt();
    std::unique_ptr<AstStmt> parseVarOrDestructureStmt(bool isVal, bool isLateinit = false);
    std::unique_ptr<AstStmt> parseWhileStmt(std::string label);
    std::unique_ptr<AstStmt> parseDoWhileStmt(std::string label);
    std::unique_ptr<AstStmt> parseForStmt(std::string label);
    std::unique_ptr<AstStmt> parseDeferStmt();

    std::unique_ptr<AstExpr> parseExpr();
    std::unique_ptr<AstExpr> parsePrec(int minPrec);
    std::unique_ptr<AstExpr> parsePrefix();
    std::unique_ptr<AstExpr> parsePostfix(std::unique_ptr<AstExpr> base);
    std::unique_ptr<AstExpr> parsePrimary();
    std::unique_ptr<AstExpr> parseIfExpr();
    std::unique_ptr<AstExpr> parseWhenExpr();
    std::unique_ptr<AstExpr> parseBlockExpr();
    std::unique_ptr<AstExpr> parseReturnExpr();
    std::unique_ptr<AstExpr> parseStringTemplate();

    bool tryParseInlineArrayCallArgs(const std::string& calleeName, std::vector<AstTypeName>& outTypeArgs, std::shared_ptr<AstExpr>& outLenExpr);
    bool tryParseGenericCallTypeArgs(std::vector<AstTypeName>& outTypeArgs);
    bool isKnownInfixOp(const Token& tok) const;
    uint64_t computeTokenRangeHash(size_t startPos, size_t endPos) const;
    int binaryPrecedence(size_t offset, BinaryOp& outOp, std::string& outInfix, int& outConsumeCount) const;

    std::vector<Token> m_tokens;
    DiagnosticEngine& m_diag;
    size_t m_pos = 0;
    bool m_allowPreludeBuiltins = false;
    bool m_disallowTrailingLambda = false;
};

} // namespace yk
