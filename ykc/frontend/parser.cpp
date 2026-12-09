#include "frontend/parser.hpp"

namespace yk {

Parser::Parser(std::vector<Token> tokens, DiagnosticEngine& diag, bool allowPreludeBuiltins) : m_tokens(std::move(tokens)), m_diag(diag), m_allowPreludeBuiltins(allowPreludeBuiltins) {}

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

bool Parser::checkSoftKeyword(const char* word) const {
    return check(TokenKind::Identifier) && peek().text == word;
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
            if (check(TokenKind::KwFun) || check(TokenKind::KwVal) || check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwStruct) || checkSoftKeyword("data") || checkSoftKeyword("public") ||
                checkSoftKeyword("internal") || checkSoftKeyword("private") || check(TokenKind::At)) {
                return;
            }
            continue;
        }
        if (check(TokenKind::KwFun) || check(TokenKind::KwVal) || check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwStruct)) {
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
    if (match(TokenKind::Lt)) {
        if (tn.name == "InlineArray") {
            AstTypeName elem = parseTypeName();
            tn.typeArgs.push_back(std::move(elem));
            expect(TokenKind::Comma, "expected ',' in InlineArray<T, N>");
            auto lenExpr = parsePrec(9); // 允许常量与算术表达式，停在 '>' 之前
            tn.arrayLenExpr = std::shared_ptr<AstExpr>(std::move(lenExpr));
            expect(TokenKind::Gt, "expected '>' after InlineArray length");
        } else {
            while (!isAtEnd() && !check(TokenKind::Gt)) {
                tn.typeArgs.push_back(parseTypeName());
                if (!match(TokenKind::Comma)) {
                    break;
                }
            }
            expect(TokenKind::Gt, "expected '>' after type arguments");
        }
    }
    return tn;
}

std::vector<AstAnnotation> Parser::parseAnnotations() {
    std::vector<AstAnnotation> anns;
    while (match(TokenKind::At)) {
        AstAnnotation ann;
        ann.loc = previous().loc;
        ann.name = parseIdentifierName("annotation name");
        if (match(TokenKind::LParen)) {
            parseCallArgs(ann.args);
            expect(TokenKind::RParen, "expected ')' after annotation arguments");
        }
        skipSeparators();
        anns.push_back(std::move(ann));
    }
    return anns;
}

Parser::DeclModifiers Parser::parseDeclModifiers() {
    DeclModifiers mods;
    mods.annotations = parseAnnotations();

    bool progressed = true;
    while (progressed) {
        progressed = false;
        if (checkSoftKeyword("public") || checkSoftKeyword("internal") || checkSoftKeyword("private")) {
            if (mods.hasExplicitVis) {
                m_diag.error(peek().loc, "duplicate visibility modifier");
            }
            std::string vis = advance().text;
            mods.hasExplicitVis = true;
            if (vis == "public") {
                mods.visibility = AstVisibility::Public;
            } else if (vis == "private") {
                mods.visibility = AstVisibility::Private;
            } else {
                mods.visibility = AstVisibility::Internal;
            }
            progressed = true;
        } else if (match(TokenKind::KwConst)) {
            mods.isConst = true;
            progressed = true;
        } else if (checkSoftKeyword("data")) {
            advance();
            mods.isData = true;
            progressed = true;
        } else if (checkSoftKeyword("mutating")) {
            advance();
            mods.isMutating = true;
            progressed = true;
        } else if (checkSoftKeyword("operator")) {
            advance();
            mods.isOperator = true;
            progressed = true;
        } else if (checkSoftKeyword("infix")) {
            advance();
            mods.isInfix = true;
            progressed = true;
        }
        while (check(TokenKind::At)) {
            auto more = parseAnnotations();
            mods.annotations.insert(mods.annotations.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
            progressed = true;
        }
        skipSeparators();
    }
    return mods;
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
    DeclModifiers mods = parseDeclModifiers();

    if (match(TokenKind::KwFun)) {
        size_t idx = mod.functions.size();
        mod.functions.push_back(parseFuncDecl(std::move(mods)));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Func, idx});
        return;
    }
    if (match(TokenKind::KwVal)) {
        size_t idx = mod.globals.size();
        mod.globals.push_back(parseGlobalVarDecl(true, std::move(mods)));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Global, idx});
        return;
    }
    if (match(TokenKind::KwVar)) {
        size_t idx = mod.globals.size();
        mod.globals.push_back(parseGlobalVarDecl(false, std::move(mods)));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Global, idx});
        return;
    }
    if (match(TokenKind::KwStruct)) {
        size_t idx = mod.structs.size();
        mod.structs.push_back(parseStructDecl(std::move(mods)));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Struct, idx});
        return;
    }

    m_diag.error(peek().loc, "expected top-level declaration ('fun', 'val', 'var', 'const val', or 'struct')");
    synchronizeTopLevel();
}

AstGlobalVarDecl Parser::parseGlobalVarDecl(bool isVal, DeclModifiers mods) {
    AstGlobalVarDecl decl;
    decl.loc = previous().loc;
    decl.visibility = mods.visibility;
    decl.isVal = isVal;
    decl.isConst = mods.isConst;
    decl.annotations = std::move(mods.annotations);
    if (decl.isConst && !isVal) {
        m_diag.error(decl.loc, "'const' can only modify 'val'");
    }
    if (mods.isData || mods.isMutating || mods.isOperator || mods.isInfix) {
        m_diag.error(decl.loc, "invalid modifier on variable declaration");
    }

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

AstFuncDecl Parser::parseFuncDecl(DeclModifiers mods, bool expectTrailingSep) {
    AstFuncDecl fn;
    fn.loc = previous().loc;
    fn.visibility = mods.visibility;
    fn.isMutating = mods.isMutating;
    fn.isOperator = mods.isOperator;
    fn.isInfix = mods.isInfix;
    fn.annotations = std::move(mods.annotations);
    if (mods.isConst || mods.isData) {
        m_diag.error(fn.loc, "invalid modifier on function declaration");
    }
    fn.name = parseIdentifierName("function name");

    expect(TokenKind::LParen, "expected '(' after function name");
    if (!check(TokenKind::RParen)) {
        while (!isAtEnd()) {
            AstParam param;
            param.annotations = parseAnnotations();
            param.loc = peek().loc;
            param.name = parseIdentifierName("parameter name");
            expect(TokenKind::Colon, "expected ':' after parameter name");
            param.type = parseTypeName();
            if (match(TokenKind::Assign)) {
                param.defaultValue = parseExpr();
            }
            fn.params.push_back(std::move(param));
            if (!match(TokenKind::Comma)) {
                break;
            }
            if (check(TokenKind::RParen)) {
                break;
            }
        }
    }
    expect(TokenKind::RParen, "expected ')' after parameter list");

    if (match(TokenKind::Colon)) {
        fn.hasReturnType = true;
        fn.returnType = parseTypeName();
    }

    while (check(TokenKind::Newline) && (peek(1).kind == TokenKind::LBrace || peek(1).kind == TokenKind::Assign)) {
        advance();
    }

    bool hasNativeAnn = false;
    for (const auto& ann : fn.annotations) {
        if (ann.name == "Native") {
            hasNativeAnn = true;
            break;
        }
    }

    if (match(TokenKind::Assign)) {
        fn.isExprBody = true;
        fn.body = parseExpr();
        if (expectTrailingSep && !expectSeparatorOrEnd("function declaration")) {
            synchronizeTopLevel();
        }
    } else if (check(TokenKind::LBrace)) {
        fn.isExprBody = false;
        fn.body = parseBlockExpr();
        if (expectTrailingSep && !expectSeparatorOrEnd("function declaration")) {
            synchronizeTopLevel();
        }
    } else if (hasNativeAnn || m_allowPreludeBuiltins) {
        fn.isExprBody = false;
        if (expectTrailingSep && !expectSeparatorOrEnd(hasNativeAnn ? "@Native function declaration" : "prelude builtin function declaration")) {
            synchronizeTopLevel();
        }
    } else {
        m_diag.error(peek().loc, "expected '{' or '=' in function declaration");
        if (expectTrailingSep) {
            synchronizeTopLevel();
        }
    }

    return fn;
}

AstStructDecl Parser::parseStructDecl(DeclModifiers mods) {
    AstStructDecl st;
    st.loc = previous().loc;
    st.visibility = mods.visibility;
    st.isData = mods.isData;
    st.annotations = std::move(mods.annotations);
    if (mods.isConst || mods.isMutating || mods.isOperator || mods.isInfix) {
        m_diag.error(st.loc, "invalid modifier on struct declaration");
    }
    st.name = parseIdentifierName("struct name");

    if (match(TokenKind::LParen)) {
        st.hasPrimaryCtor = true;
        if (!check(TokenKind::RParen)) {
            while (!isAtEnd()) {
                AstParam param;
                param.annotations = parseAnnotations();
                param.loc = peek().loc;
                if (match(TokenKind::KwVal)) {
                    param.hasValVar = true;
                    param.isVal = true;
                } else if (match(TokenKind::KwVar)) {
                    param.hasValVar = true;
                    param.isVal = false;
                }
                param.name = parseIdentifierName("constructor parameter name");
                expect(TokenKind::Colon, "expected ':' after constructor parameter name");
                param.type = parseTypeName();
                if (match(TokenKind::Assign)) {
                    param.defaultValue = parseExpr();
                }
                st.primaryParams.push_back(std::move(param));
                if (!match(TokenKind::Comma)) {
                    break;
                }
                if (check(TokenKind::RParen)) {
                    break;
                }
            }
        }
        expect(TokenKind::RParen, "expected ')' after primary constructor parameters");
    }

    while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
        advance();
    }

    if (match(TokenKind::LBrace)) {
        skipSeparators();
        while (!isAtEnd() && !check(TokenKind::RBrace)) {
            size_t before = m_pos;
            DeclModifiers memMods = parseDeclModifiers();

            if (checkSoftKeyword("init")) {
                advance();
                if (memMods.hasExplicitVis || memMods.isConst || memMods.isData || memMods.isMutating || memMods.isOperator || memMods.isInfix) {
                    m_diag.error(previous().loc, "invalid modifier on 'init' block");
                }
                auto initBody = parseBlockExpr();
                size_t idx = st.initBlocks.size();
                st.initBlocks.push_back(std::move(initBody));
                st.initOrder.push_back(AstStructMemberItem{AstStructMemberItem::Kind::InitBlock, idx});
                expectSeparatorOrEnd("init block");
            } else if (checkSoftKeyword("constructor")) {
                SourceLoc cLoc = advance().loc;
                AstSecondaryCtor ctor;
                ctor.loc = cLoc;
                ctor.visibility = memMods.visibility;
                expect(TokenKind::LParen, "expected '(' after 'constructor'");
                if (!check(TokenKind::RParen)) {
                    while (!isAtEnd()) {
                        AstParam p;
                        p.loc = peek().loc;
                        p.name = parseIdentifierName("parameter name");
                        expect(TokenKind::Colon, "expected ':' after parameter name");
                        p.type = parseTypeName();
                        if (match(TokenKind::Assign)) {
                            p.defaultValue = parseExpr();
                        }
                        ctor.params.push_back(std::move(p));
                        if (!match(TokenKind::Comma)) {
                            break;
                        }
                        if (check(TokenKind::RParen)) {
                            break;
                        }
                    }
                }
                expect(TokenKind::RParen, "expected ')' after constructor parameters");
                if (match(TokenKind::Colon)) {
                    if (match(TokenKind::KwThis)) {
                        ctor.hasDelegateThis = true;
                        expect(TokenKind::LParen, "expected '(' after 'this'");
                        parseCallArgs(ctor.delegateArgs);
                        expect(TokenKind::RParen, "expected ')' after constructor delegation arguments");
                    } else {
                        m_diag.error(peek().loc, "expected 'this' in secondary constructor delegation");
                    }
                }
                while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
                    advance();
                }
                if (check(TokenKind::LBrace)) {
                    ctor.body = parseBlockExpr();
                } else {
                    auto emptyBlk = std::make_unique<AstExpr>();
                    emptyBlk->kind = AstExpr::Kind::Block;
                    emptyBlk->loc = ctor.loc;
                    ctor.body = std::move(emptyBlk);
                }
                st.secondaryCtors.push_back(std::move(ctor));
                expectSeparatorOrEnd("secondary constructor");
            } else if (match(TokenKind::KwFun)) {
                st.methods.push_back(parseFuncDecl(std::move(memMods)));
            } else if (match(TokenKind::KwVal) || match(TokenKind::KwVar)) {
                bool isValField = (previous().kind == TokenKind::KwVal);
                AstStructFieldDecl fld;
                fld.loc = previous().loc;
                fld.visibility = memMods.visibility;
                fld.isVal = isValField;
                fld.annotations = std::move(memMods.annotations);
                fld.name = parseIdentifierName("field name");
                if (match(TokenKind::Colon)) {
                    fld.hasTypeAnnot = true;
                    fld.typeAnnot = parseTypeName();
                }
                if (match(TokenKind::Assign)) {
                    fld.initExpr = parseExpr();
                }
                size_t idx = st.bodyFields.size();
                st.bodyFields.push_back(std::move(fld));
                st.initOrder.push_back(AstStructMemberItem{AstStructMemberItem::Kind::Field, idx});
                expectSeparatorOrEnd("struct field declaration");
            } else {
                m_diag.error(peek().loc, "expected struct member ('val', 'var', 'fun', 'init', or 'constructor')");
                synchronizeStmt();
            }

            skipSeparators();
            if (m_pos == before) {
                advance();
            }
        }
        expect(TokenKind::RBrace, "expected '}' at end of struct");
    }

    expectSeparatorOrEnd("struct declaration");
    return st;
}

void Parser::parseCallArgs(std::vector<AstCallArg>& outArgs) {
    if (check(TokenKind::RParen)) {
        return;
    }
    bool sawNamed = false;
    while (!isAtEnd()) {
        AstCallArg arg;
        arg.loc = peek().loc;
        if (check(TokenKind::Identifier) && peek(1).kind == TokenKind::Assign) {
            arg.name = advance().text;
            advance(); // '='
            sawNamed = true;
        } else if (sawNamed) {
            m_diag.error(peek().loc, "positional argument must appear before named arguments");
        }
        arg.value = parseExpr();
        outArgs.push_back(std::move(arg));
        if (!match(TokenKind::Comma)) {
            break;
        }
        if (check(TokenKind::RParen)) {
            break;
        }
    }
}

std::unique_ptr<AstTrailingLambda> Parser::parseTrailingLambda() {
    auto lam = std::make_unique<AstTrailingLambda>();
    lam->loc = peek().loc;
    expect(TokenKind::LBrace, "expected '{'");
    skipSeparators();

    // 检查是否带参数声明 `i -> ...`
    if (check(TokenKind::Identifier) && peek(1).kind == TokenKind::Arrow) {
        lam->hasParam = true;
        lam->paramName = advance().text;
        advance(); // '->'
        skipSeparators();
    }

    auto blk = std::make_unique<AstExpr>();
    blk->kind = AstExpr::Kind::Block;
    blk->loc = lam->loc;
    while (!isAtEnd() && !check(TokenKind::RBrace)) {
        size_t before = m_pos;
        auto stmt = parseStmt();
        if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
            m_diag.error(peek().loc, "'++' and '--' can only be used as statements, not expressions");
            advance();
        }
        bool hasSep = check(TokenKind::Newline) || check(TokenKind::Semicolon);
        if (!hasSep && !check(TokenKind::RBrace) && !isAtEnd()) {
            m_diag.error(peek().loc, "expected newline, ';', or '}' after statement");
            synchronizeStmt();
        }
        skipSeparators();
        if (check(TokenKind::RBrace) && stmt->kind == AstStmt::Kind::Expr) {
            blk->tailExpr = std::move(stmt->expr);
        } else {
            blk->stmts.push_back(std::move(stmt));
        }
        if (m_pos == before) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}'");
    lam->body = std::move(blk);
    return lam;
}

std::unique_ptr<AstStmt> Parser::parseStmt() {
    if (match(TokenKind::KwVal)) {
        return parseVarOrDestructureStmt(true);
    }
    if (match(TokenKind::KwVar)) {
        return parseVarOrDestructureStmt(false);
    }
    if (match(TokenKind::KwDefer)) {
        return parseDeferStmt();
    }
    if (checkSoftKeyword("operator") && peek(1).kind == TokenKind::KwFun) {
        DeclModifiers mods = parseDeclModifiers();
        advance(); // 'fun'
        auto stmt = std::make_unique<AstStmt>();
        stmt->kind = AstStmt::Kind::LocalFunc;
        stmt->localFunc = std::make_unique<AstFuncDecl>(parseFuncDecl(std::move(mods), false));
        stmt->loc = stmt->localFunc->loc;
        return stmt;
    }
    if (match(TokenKind::KwFun)) {
        DeclModifiers mods;
        auto stmt = std::make_unique<AstStmt>();
        stmt->kind = AstStmt::Kind::LocalFunc;
        stmt->localFunc = std::make_unique<AstFuncDecl>(parseFuncDecl(std::move(mods), false));
        stmt->loc = stmt->localFunc->loc;
        return stmt;
    }

    // 检查循环标签 `label@ ...`
    if (check(TokenKind::Identifier) && peek(1).kind == TokenKind::At && peek(0).loc.offset + peek(0).loc.length == peek(1).loc.offset) {
        std::string label = advance().text;
        advance(); // '@'
        skipSeparators();
        if (match(TokenKind::KwWhile)) {
            return parseWhileStmt(std::move(label));
        }
        if (match(TokenKind::KwFor)) {
            return parseForStmt(std::move(label));
        }
        if (checkSoftKeyword("do")) {
            advance();
            return parseDoWhileStmt(std::move(label));
        }
        m_diag.error(peek().loc, "label can only precede 'while', 'do', or 'for' loop");
    }

    if (match(TokenKind::KwWhile)) {
        return parseWhileStmt("");
    }
    if (match(TokenKind::KwFor)) {
        return parseForStmt("");
    }
    if (checkSoftKeyword("do") && (peek(1).kind == TokenKind::LBrace || (peek(1).kind == TokenKind::Newline && peek(2).kind == TokenKind::LBrace))) {
        advance();
        return parseDoWhileStmt("");
    }

    if (match(TokenKind::PlusPlus) || match(TokenKind::MinusMinus)) {
        Token opTok = previous();
        auto target = parsePrefix();
        auto stmt = std::make_unique<AstStmt>();
        stmt->kind = AstStmt::Kind::IncDec;
        stmt->loc = opTok.loc;
        stmt->isIncrement = (opTok.kind == TokenKind::PlusPlus);
        stmt->isPrefixIncDec = true;
        stmt->target = std::move(target);
        return stmt;
    }

    auto expr = parseExpr();

    if (match(TokenKind::PlusPlus) || match(TokenKind::MinusMinus)) {
        Token opTok = previous();
        auto stmt = std::make_unique<AstStmt>();
        stmt->kind = AstStmt::Kind::IncDec;
        stmt->loc = opTok.loc;
        stmt->isIncrement = (opTok.kind == TokenKind::PlusPlus);
        stmt->isPrefixIncDec = false;
        stmt->target = std::move(expr);
        return stmt;
    }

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

std::unique_ptr<AstStmt> Parser::parseVarOrDestructureStmt(bool isVal) {
    SourceLoc kwLoc = previous().loc;
    if (match(TokenKind::LParen)) {
        auto stmt = std::make_unique<AstStmt>();
        stmt->kind = AstStmt::Kind::DestructureDecl;
        stmt->loc = kwLoc;
        stmt->isVal = isVal;
        if (!check(TokenKind::RParen)) {
            while (!isAtEnd()) {
                AstDestructureItem item;
                item.loc = peek().loc;
                std::string name = parseIdentifierName("destructured variable name");
                if (name == "_") {
                    item.isWildcard = true;
                } else {
                    item.name = std::move(name);
                }
                if (match(TokenKind::Colon)) {
                    item.hasTypeAnnot = true;
                    item.typeAnnot = parseTypeName();
                }
                stmt->destructureItems.push_back(std::move(item));
                if (!match(TokenKind::Comma)) {
                    break;
                }
                if (check(TokenKind::RParen)) {
                    break;
                }
            }
        }
        expect(TokenKind::RParen, "expected ')' after destructuring declaration");
        expect(TokenKind::Assign, "destructuring declaration must have '=' initializer");
        stmt->initExpr = parseExpr();
        return stmt;
    }

    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::VarDecl;
    stmt->loc = kwLoc;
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

std::unique_ptr<AstStmt> Parser::parseWhileStmt(std::string label) {
    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::While;
    stmt->loc = previous().loc;
    stmt->label = std::move(label);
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

std::unique_ptr<AstStmt> Parser::parseDoWhileStmt(std::string label) {
    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::DoWhile;
    stmt->loc = previous().loc;
    stmt->label = std::move(label);

    while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
        advance();
    }
    if (check(TokenKind::LBrace)) {
        stmt->body = parseBlockExpr();
    } else {
        m_diag.error(peek().loc, "expected '{' after 'do'");
        auto block = std::make_unique<AstExpr>();
        block->kind = AstExpr::Kind::Block;
        block->loc = stmt->loc;
        stmt->body = std::move(block);
    }

    if (check(TokenKind::Newline) && peek(1).kind == TokenKind::KwWhile) {
        advance();
    }
    expect(TokenKind::KwWhile, "expected 'while' after 'do' block");
    expect(TokenKind::LParen, "expected '(' after 'while'");
    stmt->cond = parseExpr();
    expect(TokenKind::RParen, "expected ')' after do-while condition");
    return stmt;
}

std::unique_ptr<AstStmt> Parser::parseForStmt(std::string label) {
    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::For;
    stmt->loc = previous().loc;
    stmt->label = std::move(label);

    expect(TokenKind::LParen, "expected '(' after 'for'");
    if (match(TokenKind::LParen)) {
        stmt->forIsDestructure = true;
        if (!check(TokenKind::RParen)) {
            while (!isAtEnd()) {
                AstDestructureItem item;
                item.loc = peek().loc;
                std::string name = parseIdentifierName("loop variable name");
                if (name == "_") {
                    item.isWildcard = true;
                } else {
                    item.name = std::move(name);
                }
                if (match(TokenKind::Colon)) {
                    item.hasTypeAnnot = true;
                    item.typeAnnot = parseTypeName();
                }
                stmt->destructureItems.push_back(std::move(item));
                if (!match(TokenKind::Comma)) {
                    break;
                }
                if (check(TokenKind::RParen)) {
                    break;
                }
            }
        }
        expect(TokenKind::RParen, "expected ')' after destructuring loop variable");
    } else {
        stmt->varName = parseIdentifierName("loop variable name");
        if (match(TokenKind::Colon)) {
            stmt->hasTypeAnnot = true;
            stmt->typeAnnot = parseTypeName();
        }
    }

    expect(TokenKind::KwIn, "expected 'in' in 'for' loop");
    stmt->iterable = parseExpr();
    expect(TokenKind::RParen, "expected ')' after 'for' clause");

    while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
        advance();
    }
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

std::unique_ptr<AstStmt> Parser::parseDeferStmt() {
    auto stmt = std::make_unique<AstStmt>();
    stmt->kind = AstStmt::Kind::Defer;
    stmt->loc = previous().loc;
    while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
        advance();
    }
    if (!check(TokenKind::LBrace)) {
        m_diag.error(peek().loc, "expected '{' after 'defer'");
        auto block = std::make_unique<AstExpr>();
        block->kind = AstExpr::Kind::Block;
        block->loc = stmt->loc;
        stmt->body = std::move(block);
        return stmt;
    }
    stmt->body = parseBlockExpr();
    return stmt;
}

bool Parser::isKnownInfixOp(const Token& tok) const {
    if (tok.kind != TokenKind::Identifier) {
        return false;
    }
    return tok.text == "and" || tok.text == "or" || tok.text == "xor" || tok.text == "shl" || tok.text == "shr" || tok.text == "ushr" || tok.text == "until" || tok.text == "downTo" || tok.text == "step";
}

int Parser::binaryPrecedence(size_t offset, BinaryOp& outOp, std::string& outInfix, int& outConsumeCount) const {
    // 严格按 LANG 5.1 优先级表（数值越大优先级越高）
    const Token& t0 = peek(offset);
    outConsumeCount = 1;
    outInfix.clear();

    switch (t0.kind) {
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
    case TokenKind::DotDot:
        outOp = BinaryOp::RangeTo;
        return 8;
    case TokenKind::DotDotLt:
        outOp = BinaryOp::RangeUntil;
        return 8;
    case TokenKind::Identifier:
        if (isKnownInfixOp(t0)) {
            outOp = BinaryOp::Infix;
            outInfix = t0.text;
            return 7;
        }
        return 0;
    case TokenKind::KwIn:
        outOp = BinaryOp::In;
        return 5;
    case TokenKind::Bang:
        if (peek(offset + 1).kind == TokenKind::KwIn) {
            outOp = BinaryOp::NotIn;
            outConsumeCount = 2;
            return 5;
        }
        return 0;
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
    case TokenKind::EqEqEq:
    case TokenKind::NeqEqEq:
        m_diag.error(t0.loc, "reference equality '===' / '!==' is only supported on reference types (requires M2)");
        outOp = (t0.kind == TokenKind::EqEqEq) ? BinaryOp::Eq : BinaryOp::Neq;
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
            break;
        }
        BinaryOp op = BinaryOp::Add;
        std::string infixName;
        int consumeCount = 1;
        int prec = binaryPrecedence(0, op, infixName, consumeCount);
        if (prec < minPrec) {
            break;
        }
        Token opTok = advance();
        if (consumeCount == 2) {
            advance();
        }
        if (op == BinaryOp::Infix) {
            // 行尾中缀运算符允许换行
            match(TokenKind::Newline);
        }
        auto right = parsePrec(prec + 1);
        auto bin = std::make_unique<AstExpr>();
        bin->kind = AstExpr::Kind::Binary;
        bin->loc = opTok.loc;
        bin->binaryOp = op;
        bin->infixName = std::move(infixName);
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
            if (peek(1).kind != TokenKind::LParen && peek(1).kind != TokenKind::Dot && peek(1).kind != TokenKind::LBracket) {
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
        unary->operand = parsePrec(11);
        return unary;
    }

    if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
        m_diag.error(peek().loc, "'++' and '--' can only be used as statements, not expressions");
        advance();
    }

    auto base = parsePrimary();
    return parsePostfix(std::move(base));
}

bool Parser::tryParseInlineArrayCallArgs(const std::string& calleeName, std::vector<AstTypeName>& outTypeArgs, std::shared_ptr<AstExpr>& outLenExpr) {
    size_t savedPos = m_pos;
    if (!match(TokenKind::Lt)) {
        return false;
    }
    if (calleeName == "InlineArray") {
        AstTypeName elem = parseTypeName();
        if (!match(TokenKind::Comma)) {
            m_pos = savedPos;
            return false;
        }
        auto lenExpr = parsePrec(9);
        if (!match(TokenKind::Gt)) {
            m_pos = savedPos;
            return false;
        }
        if (check(TokenKind::LBrace) || check(TokenKind::LParen)) {
            outTypeArgs.push_back(std::move(elem));
            outLenExpr = std::shared_ptr<AstExpr>(std::move(lenExpr));
            return true;
        }
    } else if (calleeName == "inlineArrayOf") {
        AstTypeName elem = parseTypeName();
        if (match(TokenKind::Gt) && check(TokenKind::LParen)) {
            outTypeArgs.push_back(std::move(elem));
            return true;
        }
    }
    m_pos = savedPos;
    return false;
}

std::unique_ptr<AstExpr> Parser::parsePostfix(std::unique_ptr<AstExpr> base) {
    while (!isAtEnd()) {
        if (match(TokenKind::Dot)) {
            SourceLoc dotLoc = previous().loc;
            std::string memName = parseIdentifierName("member name");
            auto mem = std::make_unique<AstExpr>();
            mem->kind = AstExpr::Kind::MemberAccess;
            mem->loc = dotLoc;
            mem->object = std::move(base);
            mem->name = std::move(memName);
            base = std::move(mem);
            continue;
        }

        if (match(TokenKind::LBracket)) {
            SourceLoc brLoc = previous().loc;
            auto idx = parseExpr();
            expect(TokenKind::RBracket, "expected ']' after index expression");
            auto acc = std::make_unique<AstExpr>();
            acc->kind = AstExpr::Kind::IndexAccess;
            acc->loc = brLoc;
            acc->object = std::move(base);
            acc->indexExpr = std::move(idx);
            base = std::move(acc);
            continue;
        }

        if (base->kind == AstExpr::Kind::Ident && (base->name == "InlineArray" || base->name == "inlineArrayOf") && check(TokenKind::Lt)) {
            std::vector<AstTypeName> typeArgs;
            std::shared_ptr<AstExpr> lenExpr;
            if (tryParseInlineArrayCallArgs(base->name, typeArgs, lenExpr)) {
                auto call = std::make_unique<AstExpr>();
                call->kind = AstExpr::Kind::Call;
                call->loc = base->loc;
                call->callee = std::move(base);
                call->callTypeArgs = std::move(typeArgs);
                call->callArrayLenExpr = std::move(lenExpr);
                if (match(TokenKind::LParen)) {
                    parseCallArgs(call->callArgs);
                    expect(TokenKind::RParen, "expected ')' after call arguments");
                }
                if (check(TokenKind::LBrace)) {
                    call->trailingLambda = parseTrailingLambda();
                }
                base = std::move(call);
                continue;
            }
        }

        if (match(TokenKind::LParen)) {
            auto call = std::make_unique<AstExpr>();
            call->kind = AstExpr::Kind::Call;
            call->loc = base->loc;
            call->callee = std::move(base);
            parseCallArgs(call->callArgs);
            expect(TokenKind::RParen, "expected ')' after call arguments");
            if (check(TokenKind::LBrace)) {
                call->trailingLambda = parseTrailingLambda();
            }
            base = std::move(call);
            continue;
        }

        break;
    }
    return base;
}

std::unique_ptr<AstExpr> Parser::parseStringTemplate() {
    auto node = std::make_unique<AstExpr>();
    node->kind = AstExpr::Kind::StringTemplate;
    node->loc = peek().loc;

    while (!isAtEnd()) {
        if (check(TokenKind::StringPart)) {
            node->templateParts.push_back(advance().stringValue);
        } else if (check(TokenKind::TemplateIdent)) {
            Token idTok = advance();
            auto idExpr = std::make_unique<AstExpr>();
            idExpr->kind = AstExpr::Kind::Ident;
            idExpr->loc = idTok.loc;
            idExpr->name = idTok.text;
            node->templateExprs.push_back(std::move(idExpr));
            if (check(TokenKind::StringEnd)) {
                node->templateParts.push_back(advance().stringValue);
                break;
            }
        } else if (match(TokenKind::TemplateExprStart)) {
            node->templateExprs.push_back(parseExpr());
            expect(TokenKind::TemplateExprEnd, "expected '}' closing string template expression");
            if (check(TokenKind::StringEnd)) {
                node->templateParts.push_back(advance().stringValue);
                break;
            }
        } else if (check(TokenKind::StringEnd)) {
            node->templateParts.push_back(advance().stringValue);
            break;
        } else {
            m_diag.error(peek().loc, "malformed string template");
            break;
        }
    }

    if (node->templateParts.size() <= node->templateExprs.size()) {
        node->templateParts.resize(node->templateExprs.size() + 1);
    }
    return node;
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
    if (check(TokenKind::FloatLit)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::FloatLit;
        node->loc = tok.loc;
        node->floatValue = tok.floatValue;
        node->isFloat32 = tok.isFloat32;
        node->floatOverflow = tok.floatOverflow;
        return node;
    }
    if (check(TokenKind::CharLit)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::CharLit;
        node->loc = tok.loc;
        node->charValue = tok.charValue;
        return node;
    }
    if (check(TokenKind::StringLit)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::StringLit;
        node->loc = tok.loc;
        node->stringValue = std::move(tok.stringValue);
        return node;
    }
    if (check(TokenKind::StringPart)) {
        return parseStringTemplate();
    }
    if (check(TokenKind::KwTrue) || check(TokenKind::KwFalse)) {
        Token tok = advance();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::BoolLit;
        node->loc = tok.loc;
        node->boolValue = (tok.kind == TokenKind::KwTrue);
        return node;
    }
    if (match(TokenKind::KwThis)) {
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::This;
        node->loc = previous().loc;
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
    if (match(TokenKind::KwWhen)) {
        return parseWhenExpr();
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
        if (check(TokenKind::At) && previous().loc.offset + previous().loc.length == peek().loc.offset) {
            advance();
            node->name = parseIdentifierName("label");
        }
        return node;
    }
    if (match(TokenKind::KwContinue)) {
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::Continue;
        node->loc = previous().loc;
        if (check(TokenKind::At) && previous().loc.offset + previous().loc.length == peek().loc.offset) {
            advance();
            node->name = parseIdentifierName("label");
        }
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

    if (check(TokenKind::KwElse) || (check(TokenKind::Newline) && peek(1).kind == TokenKind::KwElse)) {
        match(TokenKind::Newline);
    }
    if (match(TokenKind::KwElse)) {
        node->elseBranch = parseBranch();
    }
    return node;
}

std::unique_ptr<AstExpr> Parser::parseWhenExpr() {
    auto node = std::make_unique<AstExpr>();
    node->kind = AstExpr::Kind::When;
    node->loc = previous().loc;

    if (match(TokenKind::LParen)) {
        node->hasWhenSubject = true;
        if (match(TokenKind::KwVal)) {
            node->hasWhenSubjectVal = true;
            node->whenSubjectValName = parseIdentifierName("variable name");
            expect(TokenKind::Assign, "expected '=' in 'when (val ... = ...)'");
        }
        node->whenSubject = parseExpr();
        expect(TokenKind::RParen, "expected ')' after 'when' subject");
    }

    while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
        advance();
    }
    expect(TokenKind::LBrace, "expected '{' after 'when'");
    skipSeparators();

    while (!isAtEnd() && !check(TokenKind::RBrace)) {
        size_t before = m_pos;
        AstWhenEntry entry;
        entry.loc = peek().loc;

        if (match(TokenKind::KwElse)) {
            entry.isElse = true;
        } else {
            while (!isAtEnd()) {
                AstWhenCondition cond;
                cond.loc = peek().loc;
                if (match(TokenKind::KwIn)) {
                    cond.kind = AstWhenCondition::Kind::InRange;
                    cond.expr = parseExpr();
                } else if (check(TokenKind::Bang) && peek(1).kind == TokenKind::KwIn) {
                    advance();
                    advance();
                    cond.kind = AstWhenCondition::Kind::NotInRange;
                    cond.expr = parseExpr();
                } else {
                    cond.kind = AstWhenCondition::Kind::Expr;
                    cond.expr = parseExpr();
                }
                entry.conditions.push_back(std::move(cond));
                if (!match(TokenKind::Comma)) {
                    break;
                }
                skipSeparators();
            }
        }

        expect(TokenKind::Arrow, "expected '->' in 'when' branch");
        skipSeparators();
        if (check(TokenKind::LBrace)) {
            entry.body = parseBlockExpr();
        } else {
            auto stmt = parseStmt();
            if (stmt->kind == AstStmt::Kind::Expr) {
                entry.body = std::move(stmt->expr);
            } else {
                auto block = std::make_unique<AstExpr>();
                block->kind = AstExpr::Kind::Block;
                block->loc = stmt->loc;
                block->stmts.push_back(std::move(stmt));
                entry.body = std::move(block);
            }
        }
        node->whenEntries.push_back(std::move(entry));
        skipSeparators();
        if (m_pos == before) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' at end of 'when'");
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
        if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
            m_diag.error(peek().loc, "'++' and '--' can only be used as statements, not expressions");
            advance();
        }
        bool hasSep = check(TokenKind::Newline) || check(TokenKind::Semicolon);
        if (!hasSep && !check(TokenKind::RBrace) && !isAtEnd()) {
            m_diag.error(peek().loc, "expected newline, ';', or '}' after statement");
            synchronizeStmt();
        }
        skipSeparators();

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

    if (!check(TokenKind::Newline) && !check(TokenKind::Semicolon) && !check(TokenKind::RBrace) && !check(TokenKind::RParen) && !check(TokenKind::KwElse) && !check(TokenKind::TemplateExprEnd) && !isAtEnd()) {
        node->returnValue = parseExpr();
    }
    return node;
}

} // namespace yk
