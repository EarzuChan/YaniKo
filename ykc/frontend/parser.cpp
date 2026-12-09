#include "frontend/parser.hpp"

namespace yk {

Parser::Parser(std::vector<Token> tokens, DiagnosticEngine& diag) : m_tokens(std::move(tokens)), m_diag(diag) {}

const Token& Parser::peek(size_t ahead) const {
    if (m_pos + ahead >= m_tokens.size()) {
        return m_tokens.back();
    }
    return m_tokens[m_pos + ahead];
}

const Token& Parser::previous() const {
    return m_tokens[m_pos > 0 ? m_pos - 1 : 0];
}

bool Parser::isAtEnd() const {
    return peek().kind == TokenKind::EndOfFile;
}

const Token& Parser::advance() {
    if (!isAtEnd()) {
        ++m_pos;
    }
    return previous();
}

bool Parser::check(TokenKind kind) const {
    return peek().kind == kind;
}

bool Parser::match(TokenKind kind) {
    if (check(kind)) {
        advance();
        return true;
    }
    return false;
}

void Parser::skipSeparators() {
    while (match(TokenKind::Newline) || match(TokenKind::Semicolon)) {
    }
}

bool Parser::expectSeparatorOrEnd(const char* context) {
    if (check(TokenKind::Newline) || check(TokenKind::Semicolon) || check(TokenKind::RBrace) || isAtEnd()) {
        skipSeparators();
        return true;
    }
    m_diag.error(peek().loc, std::string("expected newline or ';' after ") + context);
    return false;
}

void Parser::synchronizeTopLevel() {
    while (!isAtEnd()) {
        if (check(TokenKind::Newline) || check(TokenKind::Semicolon)) {
            skipSeparators();
            if (check(TokenKind::KwFun) || check(TokenKind::KwVal) || check(TokenKind::KwVar)) {
                return;
            }
            continue;
        }
        if (check(TokenKind::KwFun) || check(TokenKind::KwVal) || check(TokenKind::KwVar)) {
            return;
        }
        advance();
    }
}

void Parser::synchronizeStmt() {
    while (!isAtEnd()) {
        if (check(TokenKind::Newline) || check(TokenKind::Semicolon)) {
            skipSeparators();
            return;
        }
        if (check(TokenKind::RBrace)) {
            return;
        }
        advance();
    }
}

bool Parser::expect(TokenKind kind, const char* message) {
    if (check(kind)) {
        advance();
        return true;
    }
    m_diag.error(peek().loc, message);
    return false;
}

std::string Parser::parseIdentifierName(const char* context) {
    if (check(TokenKind::Identifier)) {
        return advance().text;
    }
    if (isReservedKeyword(peek().kind)) {
        std::string msg = "reserved keyword '" + peek().text + "' cannot be used as an identifier";
        m_diag.error(peek().loc, std::move(msg));
        advance();
        return "<invalid>";
    }
    m_diag.error(peek().loc, std::string("expected identifier for ") + context);
    return "<invalid>";
}

AstTypeName Parser::parseTypeName() {
    AstTypeName tn;
    tn.loc = peek().loc;
    tn.name = parseIdentifierName("type name");
    return tn;
}

AstModule Parser::parseModule() {
    AstModule mod;
    skipSeparators();
    while (!isAtEnd()) {
        parseTopLevelDecl(mod);
        skipSeparators();
    }
    return mod;
}

void Parser::parseTopLevelDecl(AstModule& mod) {
    if (match(TokenKind::KwFun)) {
        size_t idx = mod.functions.size();
        mod.functions.push_back(parseFuncDecl());
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Func, idx});
        return;
    }
    if (match(TokenKind::KwVal)) {
        size_t idx = mod.globals.size();
        mod.globals.push_back(parseGlobalVarDecl(true));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Global, idx});
        return;
    }
    if (match(TokenKind::KwVar)) {
        size_t idx = mod.globals.size();
        mod.globals.push_back(parseGlobalVarDecl(false));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Global, idx});
        return;
    }
    m_diag.error(peek().loc, "expected top-level declaration ('fun', 'val', or 'var')");
    synchronizeTopLevel();
}

AstGlobalVarDecl Parser::parseGlobalVarDecl(bool isVal) {
    AstGlobalVarDecl decl;
    decl.loc = previous().loc;
    decl.isVal = isVal;
    decl.name = parseIdentifierName("variable name");

    if (match(TokenKind::Colon)) {
        decl.hasTypeAnnot = true;
        decl.typeAnnot = parseTypeName();
    }

    if (match(TokenKind::Assign)) {
        decl.initExpr = parseExpr();
    } else {
        m_diag.error(peek().loc, "top-level variable must have an initializer");
    }

    if (!expectSeparatorOrEnd("top-level variable declaration")) {
        synchronizeTopLevel();
    }
    return decl;
}

AstFuncDecl Parser::parseFuncDecl() {
    AstFuncDecl fn;
    fn.loc = previous().loc;
    fn.name = parseIdentifierName("function name");

    expect(TokenKind::LParen, "expected '(' after function name");
    if (!check(TokenKind::RParen)) {
        while (!isAtEnd()) {
            AstParam param;
            param.loc = peek().loc;
            param.name = parseIdentifierName("parameter name");
            expect(TokenKind::Colon, "expected ':' after parameter name");
            param.type = parseTypeName();
            fn.params.push_back(std::move(param));
            if (!match(TokenKind::Comma)) {
                break;
            }
            if (check(TokenKind::RParen)) {
                // 允许参数列表末尾尾随逗号（LANG 11）
                break;
            }
        }
    }
    expect(TokenKind::RParen, "expected ')' after parameter list");

    if (match(TokenKind::Colon)) {
        fn.hasReturnType = true;
        fn.returnType = parseTypeName();
    }

    // 允许参数列表后换行再写 '{' 或 '='
    while (check(TokenKind::Newline) && (peek(1).kind == TokenKind::LBrace || peek(1).kind == TokenKind::Assign)) {
        advance();
    }

    if (match(TokenKind::Assign)) {
        fn.isExprBody = true;
        fn.body = parseExpr();
        if (!expectSeparatorOrEnd("function declaration")) {
            synchronizeTopLevel();
        }
    } else if (check(TokenKind::LBrace)) {
        fn.isExprBody = false;
        fn.body = parseBlockExpr();
        if (!expectSeparatorOrEnd("function declaration")) {
            synchronizeTopLevel();
        }
    } else {
        m_diag.error(peek().loc, "expected '{' or '=' in function declaration");
        synchronizeTopLevel();
    }

    return fn;
}

std::unique_ptr<AstStmt> Parser::parseStmt() {
    if (match(TokenKind::KwVal)) {
        return parseVarDeclStmt(true);
    }
    if (match(TokenKind::KwVar)) {
        return parseVarDeclStmt(false);
    }
    if (match(TokenKind::KwWhile)) {
        return parseWhileStmt();
    }

    auto expr = parseExpr();
    if (check(TokenKind::Assign) || check(TokenKind::PlusAssign) || check(TokenKind::MinusAssign) || check(TokenKind::StarAssign) || check(TokenKind::SlashAssign) || check(TokenKind::PercentAssign)) {
        Token opTok = advance();
        auto stmt = std::make_unique<AstStmt>();
        stmt->kind = AstStmt::Kind::Assign;
        stmt->loc = opTok.loc;
        switch (opTok.kind) {
        case TokenKind::Assign:
            stmt->assignOp = AssignOp::Assign;
            break;
        case TokenKind::PlusAssign:
            stmt->assignOp = AssignOp::AddAssign;
            break;
        case TokenKind::MinusAssign:
            stmt->assignOp = AssignOp::SubAssign;
            break;
        case TokenKind::StarAssign:
            stmt->assignOp = AssignOp::MulAssign;
            break;
        case TokenKind::SlashAssign:
            stmt->assignOp = AssignOp::DivAssign;
            break;
        case TokenKind::PercentAssign:
            stmt->assignOp = AssignOp::RemAssign;
            break;
        default:
            break;
        }
        stmt->target = std::move(expr);
        stmt->value = parseExpr();
        return stmt;
    }

    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::Expr;
    stmt->loc = expr->loc;
    stmt->expr = std::move(expr);
    return stmt;
}

std::unique_ptr<AstStmt> Parser::parseVarDeclStmt(bool isVal) {
    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::VarDecl;
    stmt->loc = previous().loc;
    stmt->isVal = isVal;
    stmt->varName = parseIdentifierName("variable name");

    if (match(TokenKind::Colon)) {
        stmt->hasTypeAnnot = true;
        stmt->typeAnnot = parseTypeName();
    }

    if (match(TokenKind::Assign)) {
        stmt->initExpr = parseExpr();
    } else {
        m_diag.error(peek().loc, "local variable must be initialized");
    }
    return stmt;
}

std::unique_ptr<AstStmt> Parser::parseWhileStmt() {
    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::While;
    stmt->loc = previous().loc;
    expect(TokenKind::LParen, "expected '(' after 'while'");
    stmt->cond = parseExpr();
    expect(TokenKind::RParen, "expected ')' after while condition");
    if (check(TokenKind::LBrace)) {
        stmt->body = parseBlockExpr();
    } else {
        auto bodyStmt = parseStmt();
        auto block = std::make_unique<AstExpr>();
        block->kind = AstExpr::Kind::Block;
        block->loc = bodyStmt->loc;
        block->stmts.push_back(std::move(bodyStmt));
        stmt->body = std::move(block);
    }
    return stmt;
}

int Parser::binaryPrecedence(TokenKind kind, BinaryOp& outOp) {
    // 严格按 LANG 5.1 优先级表（数值越大优先级越高）
    switch (kind) {
    case TokenKind::Star:
        outOp = BinaryOp::Mul;
        return 10;
    case TokenKind::Slash:
        outOp = BinaryOp::Div;
        return 10;
    case TokenKind::Percent:
        outOp = BinaryOp::Rem;
        return 10;
    case TokenKind::Plus:
        outOp = BinaryOp::Add;
        return 9;
    case TokenKind::Minus:
        outOp = BinaryOp::Sub;
        return 9;
    case TokenKind::Lt:
        outOp = BinaryOp::Lt;
        return 4;
    case TokenKind::Le:
        outOp = BinaryOp::Le;
        return 4;
    case TokenKind::Gt:
        outOp = BinaryOp::Gt;
        return 4;
    case TokenKind::Ge:
        outOp = BinaryOp::Ge;
        return 4;
    case TokenKind::Eq:
        outOp = BinaryOp::Eq;
        return 3;
    case TokenKind::Neq:
        outOp = BinaryOp::Neq;
        return 3;
    case TokenKind::AndAnd:
        outOp = BinaryOp::And;
        return 2;
    case TokenKind::OrOr:
        outOp = BinaryOp::Or;
        return 1;
    default:
        return 0;
    }
}

std::unique_ptr<AstExpr> Parser::parseExpr() {
    return parsePrec(1);
}

std::unique_ptr<AstExpr> Parser::parsePrec(int minPrec) {
    auto left = parsePrefix();

    while (!isAtEnd()) {
        if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
            m_diag.error(peek().loc, "'++' and '--' can only be used as statements, not expressions");
            advance();
            continue;
        }
        BinaryOp op = BinaryOp::Add;
        int prec = binaryPrecedence(peek().kind, op);
        if (prec < minPrec) {
            break;
        }
        Token opTok = advance();
        auto right = parsePrec(prec + 1);
        auto bin = std::make_unique<AstExpr>();
        bin->kind = AstExpr::Kind::Binary;
        bin->loc = opTok.loc;
        bin->binaryOp = op;
        bin->lhs = std::move(left);
        bin->rhs = std::move(right);
        left = std::move(bin);
    }

    return left;
}

std::unique_ptr<AstExpr> Parser::parsePrefix() {
    if (check(TokenKind::Plus) || check(TokenKind::Minus) || check(TokenKind::Bang)) {
        Token opTok = advance();
        // LANG 2.1：负号紧贴整数字面量时合并为一个字面量检查范围
        if (opTok.kind == TokenKind::Minus && check(TokenKind::IntLit) && opTok.loc.offset + opTok.loc.length == peek().loc.offset) {
            // 仅当后面不直接跟高优先级后缀调用/成员访问时才直接并入字面量
            if (peek(1).kind != TokenKind::LParen && peek(1).kind != TokenKind::Dot) {
                Token lit = advance();
                auto node = std::make_unique<AstExpr>();
                node->kind = AstExpr::Kind::IntLit;
                node->loc = SourceLoc{opTok.loc.line, opTok.loc.column, opTok.loc.offset, opTok.loc.length + lit.loc.length};
                node->intMagnitude = lit.intValue;
                node->hasNegSign = true;
                node->intSuffix = lit.intSuffix;
                node->intOverflow = lit.intOverflow;
                return node;
            }
        }

        auto unary = std::make_unique<AstExpr>();
        unary->kind = AstExpr::Kind::Unary;
        unary->loc = opTok.loc;
        unary->unaryOp = (opTok.kind == TokenKind::Plus) ? UnaryOp::Plus : (opTok.kind == TokenKind::Minus ? UnaryOp::Minus : UnaryOp::Not);
        // 一元运算符优先级高于所有二元运算符（高于 * / %）
        unary->operand = parsePrec(11);
        return unary;
    }

    if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
        m_diag.error(peek().loc, "'++' and '--' can only be used as statements, not expressions");
        advance();
    }

    auto base = parsePrimary();

    // 后缀调用 (...)
    while (match(TokenKind::LParen)) {
        auto call = std::make_unique<AstExpr>();
        call->kind = AstExpr::Kind::Call;
        call->loc = base->loc;
        if (base->kind != AstExpr::Kind::Ident) {
            m_diag.error(base->loc, "callee expression must be a function name");
        } else {
            call->name = base->name;
        }
        if (!check(TokenKind::RParen)) {
            while (!isAtEnd()) {
                call->args.push_back(parseExpr());
                if (!match(TokenKind::Comma)) {
                    break;
                }
                if (check(TokenKind::RParen)) {
                    break;
                }
            }
        }
        expect(TokenKind::RParen, "expected ')' after call arguments");
        base = std::move(call);
    }

    return base;
}

std::unique_ptr<AstExpr> Parser::parsePrimary() {
    if (check(TokenKind::IntLit)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::IntLit;
        node->loc = tok.loc;
        node->intMagnitude = tok.intValue;
        node->hasNegSign = false;
        node->intSuffix = tok.intSuffix;
        node->intOverflow = tok.intOverflow;
        return node;
    }
    if (check(TokenKind::KwTrue) || check(TokenKind::KwFalse)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::BoolLit;
        node->loc = tok.loc;
        node->boolValue = (tok.kind == TokenKind::KwTrue);
        return node;
    }
    if (check(TokenKind::Identifier)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::Ident;
        node->loc = tok.loc;
        node->name = tok.text;
        return node;
    }
    if (isReservedKeyword(peek().kind)) {
        Token tok = advance();
        m_diag.error(tok.loc, "reserved keyword '" + tok.text + "' cannot be used as an identifier");
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::Ident;
        node->loc = tok.loc;
        node->name = "<invalid>";
        return node;
    }
    if (match(TokenKind::LParen)) {
        auto inner = parseExpr();
        expect(TokenKind::RParen, "expected ')' after expression");
        return inner;
    }
    if (match(TokenKind::KwIf)) {
        return parseIfExpr();
    }
    if (check(TokenKind::LBrace)) {
        return parseBlockExpr();
    }
    if (match(TokenKind::KwReturn)) {
        return parseReturnExpr();
    }
    if (match(TokenKind::KwBreak)) {
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::Break;
        node->loc = previous().loc;
        return node;
    }
    if (match(TokenKind::KwContinue)) {
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::Continue;
        node->loc = previous().loc;
        return node;
    }

    Token bad = peek();
    m_diag.error(bad.loc, "expected expression");
    if (!isAtEnd() && bad.kind != TokenKind::Newline && bad.kind != TokenKind::Semicolon && bad.kind != TokenKind::RBrace && bad.kind != TokenKind::RParen) {
        advance();
    }
    auto errNode = std::make_unique<AstExpr>();
    errNode->kind = AstExpr::Kind::IntLit;
    errNode->loc = bad.loc;
    return errNode;
}

std::unique_ptr<AstExpr> Parser::parseIfExpr() {
    auto node = std::make_unique<AstExpr>();
    node->kind = AstExpr::Kind::If;
    node->loc = previous().loc;
    expect(TokenKind::LParen, "expected '(' after 'if'");
    node->cond = parseExpr();
    expect(TokenKind::RParen, "expected ')' after if condition");

    auto parseBranch = [this]() -> std::unique_ptr<AstExpr> {
        if (check(TokenKind::LBrace)) {
            return parseBlockExpr();
        }
        auto stmt = parseStmt();
        if (stmt->kind == AstStmt::Kind::Expr) {
            return std::move(stmt->expr);
        }
        auto block = std::make_unique<AstExpr>();
        block->kind = AstExpr::Kind::Block;
        block->loc = stmt->loc;
        block->stmts.push_back(std::move(stmt));
        return block;
    };

    node->thenBranch = parseBranch();

    // 允许 '}' 或表达式与 'else' 之间换行
    if (check(TokenKind::KwElse) || (check(TokenKind::Newline) && peek(1).kind == TokenKind::KwElse)) {
        match(TokenKind::Newline);
    }
    if (match(TokenKind::KwElse)) {
        node->elseBranch = parseBranch();
    }
    return node;
}

std::unique_ptr<AstExpr> Parser::parseBlockExpr() {
    auto block = std::make_unique<AstExpr>();
    block->kind = AstExpr::Kind::Block;
    block->loc = peek().loc;
    expect(TokenKind::LBrace, "expected '{'");
    skipSeparators();

    while (!isAtEnd() && !check(TokenKind::RBrace)) {
        size_t before = m_pos;
        auto stmt = parseStmt();
        bool hasSep = check(TokenKind::Newline) || check(TokenKind::Semicolon);
        if (!hasSep && !check(TokenKind::RBrace) && !isAtEnd()) {
            m_diag.error(peek().loc, "expected newline, ';', or '}' after statement");
            synchronizeStmt();
        }
        skipSeparators();

        // 若是块内最后一条纯表达式语句，则保留为 tailExpr（兼顾值块与 Unit 块）
        if (check(TokenKind::RBrace) && stmt->kind == AstStmt::Kind::Expr) {
            block->tailExpr = std::move(stmt->expr);
        } else {
            block->stmts.push_back(std::move(stmt));
        }

        if (m_pos == before) {
            advance();
        }
    }

    expect(TokenKind::RBrace, "expected '}'");
    return block;
}

std::unique_ptr<AstExpr> Parser::parseReturnExpr() {
    auto node = std::make_unique<AstExpr>();
    node->kind = AstExpr::Kind::Return;
    node->loc = previous().loc;

    if (!check(TokenKind::Newline) && !check(TokenKind::Semicolon) && !check(TokenKind::RBrace) && !check(TokenKind::RParen) && !check(TokenKind::KwElse) && !isAtEnd()) {
        node->returnValue = parseExpr();
    }
    return node;
}

} // namespace yk
