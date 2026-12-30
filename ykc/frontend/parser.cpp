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
    // 泛型类型闭合的 '>' 可能被词法器视作行尾二元运算符而吃掉换行；若已跨行则视为合法分隔
    if (m_pos > 0 && previous().kind == TokenKind::Gt && peek().loc.line > previous().loc.line) {
        return true;
    }
    m_diag.error(peek().loc, std::string("expected newline or ';' after ") + context);
    return false;
}

void Parser::synchronizeTopLevel() {
    while (!isAtEnd()) {
        if (check(TokenKind::Newline) || check(TokenKind::Semicolon)) {
            skipSeparators();
            if (check(TokenKind::KwFun) || check(TokenKind::KwVal) || check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwStruct) || check(TokenKind::KwClass) || check(TokenKind::KwEnum) ||
                check(TokenKind::KwInterface) || check(TokenKind::KwObject) || check(TokenKind::KwSuspend) || checkSoftKeyword("data") || checkSoftKeyword("sealed") || checkSoftKeyword("lateinit") || checkSoftKeyword("public") ||
                checkSoftKeyword("internal") || checkSoftKeyword("private") || check(TokenKind::At)) {
                return;
            }
            continue;
        }
        if (check(TokenKind::KwFun) || check(TokenKind::KwVal) || check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwStruct) || check(TokenKind::KwClass) || check(TokenKind::KwEnum) ||
            check(TokenKind::KwInterface) || check(TokenKind::KwObject) || check(TokenKind::KwSuspend)) {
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
    bool isSuspendPrefix = false;
    if (match(TokenKind::KwSuspend)) {
        isSuspendPrefix = true;
        m_usesSuspend = true;
        while (match(TokenKind::Newline)) {
        }
    }
    if (match(TokenKind::LParen)) {
        std::vector<AstTypeName> params;
        bool sawDocParamName = false;
        while (!isAtEnd() && !check(TokenKind::RParen)) {
            while (match(TokenKind::Newline)) {
            }
            if (check(TokenKind::RParen)) {
                break;
            }
            if (check(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon) {
                sawDocParamName = true;
                advance();
                advance();
            }
            params.push_back(parseTypeName());
            while (match(TokenKind::Newline)) {
            }
            if (!match(TokenKind::Comma)) {
                break;
            }
        }
        expect(TokenKind::RParen, "expected ')' in function type");
        if (match(TokenKind::Arrow)) {
            while (match(TokenKind::Newline)) {
            }
            tn.isFuncType = true;
            tn.isSuspend = isSuspendPrefix;
            tn.funcParamTypes = std::move(params);
            tn.funcReturnType = std::make_shared<AstTypeName>(parseTypeName());
        } else if (!sawDocParamName && params.size() == 1 && params[0].isFuncType) {
            if (isSuspendPrefix) {
                m_diag.error(tn.loc, "'suspend' cannot wrap a parenthesized function type");
            }
            tn = std::move(params[0]);
        } else {
            m_diag.error(peek().loc, "expected '->' in function type");
            tn.isFuncType = true;
            tn.funcParamTypes = std::move(params);
        }
        if (match(TokenKind::Question)) {
            tn.isNullable = true;
            while (match(TokenKind::Question)) {
            }
            return tn;
        }
        if (!(check(TokenKind::Dot) && peek(1).kind == TokenKind::LParen)) {
            return tn;
        }
    } else {
        tn.name = parseIdentifierName("type name");
        while (check(TokenKind::Dot) && peek(1).kind != TokenKind::LParen) {
            advance();
            tn.name += "." + parseIdentifierName("nested type name");
        }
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
        if (match(TokenKind::Question)) {
            tn.isNullable = true;
            while (match(TokenKind::Question)) {
            }
        }
    }
    // 带接收器的函数类型：ReceiverType.(P1, P2) -> Ret
    if (check(TokenKind::Dot) && peek(1).kind == TokenKind::LParen) {
        AstTypeName recv = std::move(tn);
        advance(); // '.'
        advance(); // '('
        std::vector<AstTypeName> params;
        while (!isAtEnd() && !check(TokenKind::RParen)) {
            while (match(TokenKind::Newline)) {
            }
            if (check(TokenKind::RParen)) {
                break;
            }
            if (check(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon) {
                advance();
                advance();
            }
            params.push_back(parseTypeName());
            while (match(TokenKind::Newline)) {
            }
            if (!match(TokenKind::Comma)) {
                break;
            }
        }
        expect(TokenKind::RParen, "expected ')' in receiver function type");
        AstTypeName fnTn;
        fnTn.loc = recv.loc;
        fnTn.isFuncType = true;
        fnTn.isSuspend = isSuspendPrefix;
        fnTn.isReceiverFuncType = true;
        fnTn.receiverType = std::make_shared<AstTypeName>(std::move(recv));
        fnTn.funcParamTypes = std::move(params);
        if (match(TokenKind::Arrow)) {
            while (match(TokenKind::Newline)) {
            }
            fnTn.funcReturnType = std::make_shared<AstTypeName>(parseTypeName());
        } else {
            m_diag.error(peek().loc, "expected '->' in receiver function type");
        }
        return fnTn;
    }
    if (isSuspendPrefix) {
        m_diag.error(tn.loc, "'suspend' can only modify a function type");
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
        } else if (checkSoftKeyword("sealed")) {
            advance();
            mods.isSealed = true;
            progressed = true;
        } else if (checkSoftKeyword("override")) {
            advance();
            mods.isOverride = true;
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
        } else if (checkSoftKeyword("inline")) {
            advance();
            mods.isInline = true;
            progressed = true;
        } else if (match(TokenKind::KwSuspend)) {
            if (mods.isSuspend)
                m_diag.error(previous().loc, "duplicate 'suspend' modifier");
            mods.isSuspend = true;
            m_usesSuspend = true;
            progressed = true;
        } else if (checkSoftKeyword("lateinit")) {
            advance();
            mods.isLateinit = true;
            progressed = true;
        } else if (checkSoftKeyword("annotation")) {
            advance();
            mods.isAnnotation = true;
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

bool Parser::looksLikeLocalDecl() const {
    size_t i = 0;
    auto peekAt = [&](size_t off) -> const Token& {
        if (m_pos + off >= m_tokens.size()) {
            return m_tokens.back();
        }
        return m_tokens[m_pos + off];
    };
    while (true) {
        const Token& t = peekAt(i);
        if (t.kind == TokenKind::At) {
            ++i;
            if (peekAt(i).kind != TokenKind::Identifier) {
                return false;
            }
            ++i;
            if (peekAt(i).kind == TokenKind::LParen) {
                int depth = 1;
                ++i;
                while (depth > 0 && peekAt(i).kind != TokenKind::EndOfFile) {
                    if (peekAt(i).kind == TokenKind::LParen) {
                        ++depth;
                    } else if (peekAt(i).kind == TokenKind::RParen) {
                        --depth;
                    }
                    ++i;
                }
            }
            while (peekAt(i).kind == TokenKind::Newline || peekAt(i).kind == TokenKind::Semicolon) {
                ++i;
            }
            continue;
        }
        if (t.kind == TokenKind::KwSuspend ||
            (t.kind == TokenKind::Identifier && (t.text == "public" || t.text == "internal" || t.text == "private" || t.text == "data" || t.text == "sealed" || t.text == "operator" || t.text == "inline" || t.text == "lateinit"))) {
            ++i;
            continue;
        }
        break;
    }
    const Token& k = peekAt(i);
    return k.kind == TokenKind::KwFun || k.kind == TokenKind::KwClass || k.kind == TokenKind::KwStruct || k.kind == TokenKind::KwEnum || k.kind == TokenKind::KwInterface || k.kind == TokenKind::KwVar || k.kind == TokenKind::KwVal;
}

bool Parser::looksLikePropertyAccessor() const {
    size_t i = 0;
    auto peekAt = [&](size_t off) -> const Token& {
        if (m_pos + off >= m_tokens.size()) {
            return m_tokens.back();
        }
        return m_tokens[m_pos + off];
    };
    while (peekAt(i).kind == TokenKind::Newline) {
        ++i;
    }
    bool hasVis = false;
    if (peekAt(i).kind == TokenKind::Identifier && (peekAt(i).text == "public" || peekAt(i).text == "internal" || peekAt(i).text == "private")) {
        hasVis = true;
        ++i;
    }
    const Token& kw = peekAt(i);
    if (kw.kind != TokenKind::Identifier) {
        return false;
    }
    if (kw.text == "get") {
        return peekAt(i + 1).kind == TokenKind::LParen;
    }
    if (kw.text == "set") {
        if (peekAt(i + 1).kind == TokenKind::LParen) {
            return true;
        }
        if (hasVis && peekAt(i + 1).kind != TokenKind::Colon && peekAt(i + 1).kind != TokenKind::Assign) {
            return true;
        }
    }
    return false;
}

AstModule Parser::parseModule() {
    AstModule mod;
    skipSeparators();
    while (!isAtEnd() && check(TokenKind::KwNamespace)) {
        SourceLoc nsLoc = advance().loc;
        std::string nsName = parseIdentifierName("namespace name");
        while (match(TokenKind::Dot)) {
            nsName += "." + parseIdentifierName("namespace segment");
        }
        if (mod.hasNamespace) {
            m_diag.error(nsLoc, "duplicate 'namespace' declaration in file");
        } else {
            mod.hasNamespace = true;
            mod.namespaceLoc = nsLoc;
            mod.namespaceName = std::move(nsName);
        }
        if (!expectSeparatorOrEnd("namespace declaration")) {
            synchronizeTopLevel();
        }
        skipSeparators();
    }
    while (!isAtEnd() && check(TokenKind::KwImport)) {
        AstImportDecl imp;
        imp.loc = advance().loc;
        std::string path = parseIdentifierName("import path");
        while (match(TokenKind::Dot)) {
            if (match(TokenKind::Star)) {
                imp.isWildcard = true;
                break;
            }
            path += "." + parseIdentifierName("import path segment");
        }
        imp.path = std::move(path);
        if (!imp.isWildcard && match(TokenKind::KwAs)) {
            imp.alias = parseIdentifierName("import alias");
        }
        mod.imports.push_back(std::move(imp));
        if (!(mod.imports.back().isWildcard && !isAtEnd() && peek().loc.line > mod.imports.back().loc.line)) {
            if (!expectSeparatorOrEnd("import declaration")) {
                synchronizeTopLevel();
            }
        }
        skipSeparators();
    }
    while (!isAtEnd()) {
        if (check(TokenKind::KwNamespace)) {
            SourceLoc nsLoc = advance().loc;
            m_diag.error(nsLoc, "'namespace' declaration must appear at the top of the file");
            while (!isAtEnd() && !check(TokenKind::Newline) && !check(TokenKind::Semicolon)) {
                advance();
            }
            skipSeparators();
            continue;
        }
        if (check(TokenKind::KwImport)) {
            SourceLoc impLoc = advance().loc;
            m_diag.error(impLoc, "'import' declaration must appear before other declarations");
            while (!isAtEnd() && !check(TokenKind::Newline) && !check(TokenKind::Semicolon)) {
                advance();
            }
            skipSeparators();
            continue;
        }
        parseTopLevelDecl(mod);
        skipSeparators();
    }
    mod.usesSuspend = m_usesSuspend;
    return mod;
}

void Parser::parseTopLevelDecl(AstModule& mod) {
    DeclModifiers mods = parseDeclModifiers();

    if (match(TokenKind::KwFun)) {
        if (match(TokenKind::KwInterface)) {
            size_t idx = mod.structs.size();
            mod.structs.push_back(parseTypeDecl(AstTypeDeclKind::Interface, std::move(mods), true, false, true));
            mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
            return;
        }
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
        mod.structs.push_back(parseTypeDecl(AstTypeDeclKind::Struct, std::move(mods), false, false, true));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
        return;
    }
    if (match(TokenKind::KwClass)) {
        size_t idx = mod.structs.size();
        mod.structs.push_back(parseTypeDecl(AstTypeDeclKind::Class, std::move(mods), false, false, true));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
        return;
    }
    if (match(TokenKind::KwObject)) {
        size_t idx = mod.structs.size();
        mod.structs.push_back(parseTypeDecl(AstTypeDeclKind::Object, std::move(mods), false, false, true));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
        return;
    }
    if (match(TokenKind::KwInterface)) {
        size_t idx = mod.structs.size();
        mod.structs.push_back(parseTypeDecl(AstTypeDeclKind::Interface, std::move(mods), false, false, true));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
        return;
    }
    if (match(TokenKind::KwEnum)) {
        size_t idx = mod.structs.size();
        mod.structs.push_back(parseTypeDecl(AstTypeDeclKind::Enum, std::move(mods), false, false, true));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
        return;
    }
    if (match(TokenKind::KwTypealias)) {
        size_t idx = mod.typeAliases.size();
        mod.typeAliases.push_back(parseTypeAliasDecl(std::move(mods)));
        mod.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::TypeAlias, idx});
        return;
    }

    m_diag.error(peek().loc, "expected top-level declaration ('fun', 'val', 'var', 'const val', 'struct', 'class', 'enum', 'object', 'interface', or 'typealias')");
    synchronizeTopLevel();
}

AstTypeAliasDecl Parser::parseTypeAliasDecl(DeclModifiers mods) {
    AstTypeAliasDecl decl;
    decl.loc = previous().loc;
    decl.visibility = mods.visibility;
    decl.annotations = std::move(mods.annotations);
    if (mods.isConst || mods.isData || mods.isSealed || mods.isOverride || mods.isMutating || mods.isOperator || mods.isInfix || mods.isInline || mods.isSuspend || mods.isLateinit || mods.isAnnotation) {
        m_diag.error(decl.loc, "invalid modifier on 'typealias' declaration");
    }
    decl.name = parseIdentifierName("typealias name");
    if (check(TokenKind::Lt)) {
        parseTypeParamList(decl.typeParams);
    }
    expect(TokenKind::Assign, "expected '=' in typealias declaration");
    decl.targetType = parseTypeName();
    if (!expectSeparatorOrEnd("typealias declaration")) {
        synchronizeTopLevel();
    }
    return decl;
}

void Parser::parseTypeParamList(std::vector<AstTypeParam>& out) {
    if (!match(TokenKind::Lt)) {
        return;
    }
    while (!isAtEnd() && !check(TokenKind::Gt)) {
        AstTypeParam tp;
        tp.loc = peek().loc;
        tp.name = parseIdentifierName("type parameter name");
        if (match(TokenKind::Colon)) {
            tp.hasUpperBound = true;
            tp.upperBound = parseTypeName();
        }
        out.push_back(std::move(tp));
        if (!match(TokenKind::Comma)) {
            break;
        }
        if (check(TokenKind::Gt)) {
            break;
        }
    }
    expect(TokenKind::Gt, "expected '>' after type parameter list");
}

void Parser::parseWhereClause(std::vector<AstWhereConstraint>& out) {
    if (!checkSoftKeyword("where")) {
        return;
    }
    advance();
    while (!isAtEnd()) {
        AstWhereConstraint wc;
        wc.loc = peek().loc;
        wc.paramName = parseIdentifierName("type parameter name in 'where' clause");
        expect(TokenKind::Colon, "expected ':' after type parameter name in 'where' clause");
        wc.bound = parseTypeName();
        out.push_back(std::move(wc));
        if (!match(TokenKind::Comma)) {
            break;
        }
    }
}

bool Parser::tryParseDeclReceiver(bool forFunc, AstTypeName& outReceiver, std::string& outName) {
    // 情况 1：括号开头的函数类型作为接收者，如 `fun ((Int) -> Unit).foo()`
    if (check(TokenKind::LParen)) {
        size_t savedPos = m_pos;
        size_t savedErrs = m_diag.items().size();
        AstTypeName recv = parseTypeName();
        if (m_diag.items().size() == savedErrs && match(TokenKind::Dot) && check(TokenKind::Identifier)) {
            std::string name = advance().text;
            bool ok = forFunc ? check(TokenKind::LParen) : (check(TokenKind::Colon) || check(TokenKind::Assign) || checkSoftKeyword("by"));
            if (ok) {
                outReceiver = std::move(recv);
                outName = std::move(name);
                return true;
            }
        }
        m_pos = savedPos;
        return false;
    }
    if (!check(TokenKind::Identifier)) {
        return false;
    }
    // 扫描连续的 Identifier / '.' / '<...>' / '?'，找最后一个 '.' 后紧跟成员名 + '(' 或 ':'
    size_t scan = m_pos;
    int lastDot = -1;
    int angleDepth = 0;
    while (scan < m_tokens.size()) {
        TokenKind k = m_tokens[scan].kind;
        if (k == TokenKind::Lt) {
            ++angleDepth;
            ++scan;
        } else if (k == TokenKind::Gt) {
            if (angleDepth == 0) {
                break;
            }
            --angleDepth;
            ++scan;
        } else if (angleDepth > 0) {
            if (k == TokenKind::Newline || k == TokenKind::EndOfFile || k == TokenKind::LBrace) {
                break;
            }
            ++scan;
        } else if (k == TokenKind::Dot || k == TokenKind::QuestionDot) {
            lastDot = static_cast<int>(scan);
            ++scan;
        } else if (k == TokenKind::Identifier || k == TokenKind::Question) {
            ++scan;
        } else {
            break;
        }
    }
    if (lastDot < 0 || static_cast<size_t>(lastDot + 1) >= m_tokens.size()) {
        return false;
    }
    if (m_tokens[static_cast<size_t>(lastDot + 1)].kind != TokenKind::Identifier) {
        return false;
    }
    size_t afterName = static_cast<size_t>(lastDot + 2);
    if (afterName >= m_tokens.size()) {
        return false;
    }
    TokenKind nextK = m_tokens[afterName].kind;
    bool validAfter = forFunc ? (nextK == TokenKind::LParen) : (nextK == TokenKind::Colon);
    if (!validAfter) {
        return false;
    }
    // 解析 m_pos .. lastDot-1 作为 receiverType
    AstTypeName recv;
    recv.loc = peek().loc;
    recv.name = parseIdentifierName("receiver type name");
    while (static_cast<int>(m_pos) < lastDot && match(TokenKind::Dot)) {
        recv.name += "." + parseIdentifierName("nested receiver type name");
    }
    if (static_cast<int>(m_pos) < lastDot && match(TokenKind::Lt)) {
        if (recv.name == "InlineArray") {
            AstTypeName elem = parseTypeName();
            recv.typeArgs.push_back(std::move(elem));
            expect(TokenKind::Comma, "expected ',' in InlineArray<T, N>");
            auto lenExpr = parsePrec(9);
            recv.arrayLenExpr = std::shared_ptr<AstExpr>(std::move(lenExpr));
            expect(TokenKind::Gt, "expected '>' after InlineArray length");
        } else {
            while (!isAtEnd() && !check(TokenKind::Gt)) {
                recv.typeArgs.push_back(parseTypeName());
                if (!match(TokenKind::Comma)) {
                    break;
                }
            }
            expect(TokenKind::Gt, "expected '>' after type arguments");
        }
    }
    if (static_cast<int>(m_pos) < lastDot && match(TokenKind::Question)) {
        recv.isNullable = true;
        while (static_cast<int>(m_pos) < lastDot && match(TokenKind::Question)) {
        }
    }
    if (match(TokenKind::QuestionDot)) {
        recv.isNullable = true;
    } else {
        expect(TokenKind::Dot, "expected '.' between receiver type and extension member name");
    }
    outReceiver = std::move(recv);
    outName = parseIdentifierName(forFunc ? "extension function name" : "extension property name");
    return true;
}

AstGlobalVarDecl Parser::parseGlobalVarDecl(bool isVal, DeclModifiers mods) {
    AstGlobalVarDecl decl;
    decl.loc = previous().loc;
    decl.visibility = mods.visibility;
    decl.isVal = isVal;
    decl.isConst = mods.isConst;
    decl.isLateinit = mods.isLateinit;
    decl.annotations = std::move(mods.annotations);
    if (decl.isConst && !isVal) {
        m_diag.error(decl.loc, "'const' can only modify 'val'");
    }
    if (decl.isLateinit && isVal) {
        m_diag.error(decl.loc, "'lateinit' can only modify 'var'");
    }
    if (decl.isLateinit && decl.isConst) {
        m_diag.error(decl.loc, "'lateinit' cannot be combined with 'const'");
    }
    if (mods.isData || mods.isMutating || mods.isOperator || mods.isInfix || mods.isInline || mods.isSuspend) {
        m_diag.error(decl.loc, "invalid modifier on variable declaration");
    }

    if (check(TokenKind::Lt)) {
        parseTypeParamList(decl.typeParams);
    }

    if (tryParseDeclReceiver(false, decl.receiverType, decl.name)) {
        decl.hasReceiver = true;
    } else {
        decl.name = parseIdentifierName("variable name");
    }

    if (match(TokenKind::Colon)) {
        decl.hasTypeAnnot = true;
        decl.typeAnnot = parseTypeName();
    }

    if (checkSoftKeyword("where")) {
        parseWhereClause(decl.whereConstraints);
    }

    if (match(TokenKind::Assign)) {
        decl.initExpr = parseExpr();
        if (decl.isLateinit) {
            m_diag.error(decl.loc, "'lateinit' variable cannot have an initializer");
        }
        if (decl.hasReceiver) {
            m_diag.error(decl.loc, "extension property cannot have an initializer");
        }
    } else if (checkSoftKeyword("by")) {
        advance();
        decl.delegateExpr = parseExpr();
        if (decl.isConst) {
            m_diag.error(decl.loc, "'const' variable cannot use delegation 'by'");
        }
        if (decl.isLateinit) {
            m_diag.error(decl.loc, "'lateinit' variable cannot use delegation 'by'");
        }
        if (decl.hasReceiver) {
            m_diag.error(decl.loc, "extension property cannot use delegation 'by'");
        }
    } else if (decl.hasReceiver) {
        parsePropertyAccessors(decl.name, decl.visibility, decl.isVal, decl.getter, decl.setter);
    } else if (!decl.isLateinit) {
        bool hasNativeAnn = false;
        for (const auto& ann : decl.annotations) {
            if (ann.name == "Native") {
                hasNativeAnn = true;
                break;
            }
        }
        if (!hasNativeAnn) {
            m_diag.error(peek().loc, "top-level variable must have an initializer");
        }
    }

    if (!expectSeparatorOrEnd("top-level variable declaration")) {
        synchronizeTopLevel();
    }
    return decl;
}

AstFuncDecl Parser::parseFuncDecl(DeclModifiers mods, bool expectTrailingSep, bool allowAbstract) {
    const size_t declStartPos = m_pos > 0 ? m_pos - 1 : 0;
    AstFuncDecl fn;
    fn.loc = previous().loc;
    fn.visibility = mods.visibility;
    fn.isMutating = mods.isMutating;
    fn.isOverride = mods.isOverride;
    fn.isOperator = mods.isOperator;
    fn.isInfix = mods.isInfix;
    fn.isInline = mods.isInline;
    fn.isSuspend = mods.isSuspend;
    fn.annotations = std::move(mods.annotations);
    if (mods.isConst || mods.isData || mods.isSealed) {
        m_diag.error(fn.loc, "invalid modifier on function declaration");
    }
    if (check(TokenKind::Lt)) {
        parseTypeParamList(fn.typeParams);
    }
    if (tryParseDeclReceiver(true, fn.receiverType, fn.name)) {
        fn.hasReceiver = true;
    } else {
        fn.name = parseIdentifierName("function name");
    }

    expect(TokenKind::LParen, "expected '(' after function name");
    if (!check(TokenKind::RParen)) {
        while (!isAtEnd()) {
            AstParam param;
            param.annotations = parseAnnotations();
            while (checkSoftKeyword("noinline") || checkSoftKeyword("crossinline") || checkSoftKeyword("vararg")) {
                if (checkSoftKeyword("noinline")) {
                    advance();
                    param.isNoinline = true;
                } else if (checkSoftKeyword("crossinline")) {
                    advance();
                    param.isCrossinline = true;
                } else if (checkSoftKeyword("vararg")) {
                    advance();
                    param.isVararg = true;
                }
            }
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

    if (checkSoftKeyword("where")) {
        parseWhereClause(fn.whereConstraints);
    }

    while (check(TokenKind::Newline) && (peek(1).kind == TokenKind::LBrace || peek(1).kind == TokenKind::Assign)) {
        advance();
    }

    bool hasNativeAnn = false;
    bool hasExternalAnn = false;
    for (const auto& ann : fn.annotations) {
        if (ann.name == "Native") {
            hasNativeAnn = true;
        } else if (ann.name == "External") {
            hasExternalAnn = true;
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
    } else if (hasNativeAnn || hasExternalAnn || m_allowPreludeBuiltins || allowAbstract) {
        fn.isExprBody = false;
        const char* declKind = hasExternalAnn ? "@External function declaration" : (hasNativeAnn ? "@Native function declaration" : "function declaration");
        if (expectTrailingSep && !expectSeparatorOrEnd(declKind)) {
            synchronizeTopLevel();
        }
    } else {
        m_diag.error(peek().loc, "expected '{' or '=' in function declaration");
        if (expectTrailingSep) {
            synchronizeTopLevel();
        }
    }

    fn.bodyTokenHash = computeTokenRangeHash(declStartPos, m_pos);
    return fn;
}

void Parser::parsePropertyAccessors(const std::string& propName, AstVisibility propVis, bool isVal, AstPropertyAccessor& getter, AstPropertyAccessor& setter) {
    for (int accCount = 0; accCount < 2 && looksLikePropertyAccessor(); ++accCount) {
        while (match(TokenKind::Newline)) {
        }
        SourceLoc accLoc = peek().loc;
        bool hasExplicitVis = false;
        AstVisibility vis = propVis;
        if (checkSoftKeyword("public") || checkSoftKeyword("internal") || checkSoftKeyword("private")) {
            hasExplicitVis = true;
            std::string vs = advance().text;
            vis = (vs == "public") ? AstVisibility::Public : (vs == "private" ? AstVisibility::Private : AstVisibility::Internal);
        }
        if (checkSoftKeyword("get")) {
            advance();
            if (getter.present) {
                m_diag.error(accLoc, "duplicate 'get' accessor on property '" + propName + "'");
            }
            if (hasExplicitVis && vis != propVis) {
                m_diag.error(accLoc, "getter visibility must match property visibility");
            }
            expect(TokenKind::LParen, "expected '(' after 'get'");
            expect(TokenKind::RParen, "expected ')' after 'get('");
            while (check(TokenKind::Newline) && (peek(1).kind == TokenKind::LBrace || peek(1).kind == TokenKind::Assign)) {
                advance();
            }
            getter.present = true;
            getter.loc = accLoc;
            getter.hasExplicitVis = hasExplicitVis;
            getter.visibility = vis;
            if (match(TokenKind::Assign)) {
                getter.isExprBody = true;
                getter.body = parseExpr();
            } else if (check(TokenKind::LBrace)) {
                getter.isExprBody = false;
                getter.body = parseBlockExpr();
            } else {
                m_diag.error(peek().loc, "expected '{' or '=' after 'get()'");
            }
        } else if (checkSoftKeyword("set")) {
            advance();
            if (isVal) {
                m_diag.error(accLoc, "'val' property cannot have a 'set' accessor");
            }
            if (setter.present) {
                m_diag.error(accLoc, "duplicate 'set' accessor on property '" + propName + "'");
            }
            if (vis != propVis && (vis == AstVisibility::Public || propVis == AstVisibility::Private)) {
                m_diag.error(accLoc, "setter visibility cannot be wider than property visibility");
            }
            setter.present = true;
            setter.loc = accLoc;
            setter.hasExplicitVis = hasExplicitVis;
            setter.visibility = vis;
            if (match(TokenKind::LParen)) {
                setter.paramName = parseIdentifierName("setter parameter name");
                expect(TokenKind::RParen, "expected ')' after setter parameter name");
                while (check(TokenKind::Newline) && (peek(1).kind == TokenKind::LBrace || peek(1).kind == TokenKind::Assign)) {
                    advance();
                }
                if (match(TokenKind::Assign)) {
                    setter.isExprBody = true;
                    setter.body = parseExpr();
                } else if (check(TokenKind::LBrace)) {
                    setter.isExprBody = false;
                    setter.body = parseBlockExpr();
                } else {
                    m_diag.error(peek().loc, "expected '{' or '=' after 'set(...)'");
                }
            }
        }
    }
}

void Parser::parseEnumBody(AstTypeDecl& td) {
    expect(TokenKind::LBrace, "expected '{'");
    while (match(TokenKind::Newline)) {
    }
    while (!isAtEnd() && !check(TokenKind::RBrace) && !check(TokenKind::Semicolon)) {
        size_t before = m_pos;
        AstEnumVariantDecl ev;
        ev.loc = peek().loc;
        ev.name = parseIdentifierName("enum variant name");
        if (match(TokenKind::LParen)) {
            ev.hasParens = true;
            if (!check(TokenKind::RParen)) {
                while (!isAtEnd()) {
                    AstParam p;
                    p.loc = peek().loc;
                    if (check(TokenKind::KwVal) || check(TokenKind::KwVar)) {
                        m_diag.error(peek().loc, "enum variant fields are implicitly read-only; omit 'val'/'var'");
                        advance();
                    }
                    p.name = parseIdentifierName("enum variant field name");
                    expect(TokenKind::Colon, "expected ':' after enum variant field name");
                    p.type = parseTypeName();
                    ev.params.push_back(std::move(p));
                    if (!match(TokenKind::Comma)) {
                        break;
                    }
                    if (check(TokenKind::RParen) || check(TokenKind::Semicolon) || check(TokenKind::RBrace)) {
                        break;
                    }
                }
            }
            expect(TokenKind::RParen, "expected ')' after enum variant parameters");
        }
        td.enumVariants.push_back(std::move(ev));
        if (match(TokenKind::Comma)) {
            while (match(TokenKind::Newline)) {
            }
            continue;
        }
        while (match(TokenKind::Newline)) {
        }
        if (!check(TokenKind::RBrace) && !check(TokenKind::Semicolon)) {
            m_diag.error(peek().loc, "expected ',' or ';' after enum variant");
            if (!check(TokenKind::Identifier)) {
                while (!isAtEnd() && !check(TokenKind::RBrace) && !check(TokenKind::Semicolon)) {
                    advance();
                }
                break;
            }
        }
        if (m_pos == before) {
            advance();
        }
    }
    if (match(TokenKind::Semicolon)) {
        skipSeparators();
        while (!isAtEnd() && !check(TokenKind::RBrace)) {
            size_t before = m_pos;
            DeclModifiers memMods = parseDeclModifiers();
            if (match(TokenKind::KwCompanion)) {
                if (td.companion != nullptr) {
                    m_diag.error(previous().loc, "only one 'companion' is allowed per type");
                }
                auto comp = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Companion, std::move(memMods), false, false, false));
                if (td.companion == nullptr) {
                    td.companion = std::move(comp);
                }
                expectSeparatorOrEnd("companion declaration");
            } else if (match(TokenKind::KwClass)) {
                td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Class, std::move(memMods), false, false, false)));
                expectSeparatorOrEnd("nested class declaration");
            } else if (match(TokenKind::KwStruct)) {
                td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Struct, std::move(memMods), false, false, false)));
                expectSeparatorOrEnd("nested struct declaration");
            } else if (match(TokenKind::KwEnum)) {
                td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Enum, std::move(memMods), false, false, false)));
                expectSeparatorOrEnd("nested enum declaration");
            } else if (match(TokenKind::KwObject)) {
                td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Object, std::move(memMods), false, false, false)));
                expectSeparatorOrEnd("nested object declaration");
            } else if (match(TokenKind::KwInterface)) {
                td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Interface, std::move(memMods), false, false, false)));
                expectSeparatorOrEnd("nested interface declaration");
            } else if (match(TokenKind::KwFun)) {
                if (match(TokenKind::KwInterface)) {
                    td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Interface, std::move(memMods), true, false, false)));
                    expectSeparatorOrEnd("nested fun interface declaration");
                } else {
                    td.methods.push_back(parseFuncDecl(std::move(memMods), true, false));
                }
            } else if (match(TokenKind::KwVal) || match(TokenKind::KwVar)) {
                bool isValField = (previous().kind == TokenKind::KwVal);
                AstStructFieldDecl fld;
                fld.loc = previous().loc;
                fld.visibility = memMods.visibility;
                fld.isVal = isValField;
                fld.isConst = memMods.isConst;
                fld.isOverride = memMods.isOverride;
                fld.isLateinit = memMods.isLateinit;
                fld.annotations = std::move(memMods.annotations);
                if (fld.isConst) {
                    m_diag.error(fld.loc, "'const' is only allowed on top-level, 'object', or 'companion' 'val' declarations");
                }
                if (memMods.isSuspend) {
                    m_diag.error(fld.loc, "'suspend' is only allowed on functions");
                }
                if (tryParseDeclReceiver(false, fld.receiverType, fld.name)) {
                    fld.hasReceiver = true;
                } else {
                    fld.name = parseIdentifierName("property name");
                }
                if (match(TokenKind::Colon)) {
                    fld.hasTypeAnnot = true;
                    fld.typeAnnot = parseTypeName();
                }
                if (match(TokenKind::Assign)) {
                    fld.initExpr = parseExpr();
                } else if (checkSoftKeyword("by")) {
                    advance();
                    fld.delegateExpr = parseExpr();
                }
                parsePropertyAccessors(fld.name, fld.visibility, fld.isVal, fld.getter, fld.setter);
                size_t idx = td.bodyFields.size();
                td.bodyFields.push_back(std::move(fld));
                td.initOrder.push_back(AstStructMemberItem{AstStructMemberItem::Kind::Field, idx});
                expectSeparatorOrEnd("enum property declaration");
            } else {
                m_diag.error(peek().loc, "expected enum member ('fun', 'val', 'companion', or nested type)");
                synchronizeStmt();
            }
            skipSeparators();
            if (m_pos == before) {
                advance();
            }
        }
    }
    expect(TokenKind::RBrace, "expected '}' at end of enum body");
}

void Parser::parseTypeBody(AstTypeDecl& td) {
    bool isIface = (td.kind == AstTypeDeclKind::Interface);
    expect(TokenKind::LBrace, "expected '{'");
    skipSeparators();
    while (!isAtEnd() && !check(TokenKind::RBrace)) {
        size_t before = m_pos;
        DeclModifiers memMods = parseDeclModifiers();

        if (match(TokenKind::KwCompanion)) {
            if (td.kind == AstTypeDeclKind::Companion || td.isAnonymous) {
                m_diag.error(previous().loc, "'companion' is not allowed inside a companion or anonymous object");
            }
            if (td.companion != nullptr) {
                m_diag.error(previous().loc, "only one 'companion' is allowed per type");
            }
            auto comp = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Companion, std::move(memMods), false, false, false));
            if (td.companion == nullptr) {
                td.companion = std::move(comp);
            }
            expectSeparatorOrEnd("companion declaration");
        } else if (match(TokenKind::KwClass)) {
            td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Class, std::move(memMods), false, false, false)));
            expectSeparatorOrEnd("nested class declaration");
        } else if (match(TokenKind::KwStruct)) {
            td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Struct, std::move(memMods), false, false, false)));
            expectSeparatorOrEnd("nested struct declaration");
        } else if (match(TokenKind::KwEnum)) {
            td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Enum, std::move(memMods), false, false, false)));
            expectSeparatorOrEnd("nested enum declaration");
        } else if (match(TokenKind::KwObject)) {
            td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Object, std::move(memMods), false, false, false)));
            expectSeparatorOrEnd("nested object declaration");
        } else if (match(TokenKind::KwInterface)) {
            td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Interface, std::move(memMods), false, false, false)));
            expectSeparatorOrEnd("nested interface declaration");
        } else if (match(TokenKind::KwFun)) {
            if (match(TokenKind::KwInterface)) {
                td.nestedTypes.push_back(std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Interface, std::move(memMods), true, false, false)));
                expectSeparatorOrEnd("nested fun interface declaration");
            } else {
                td.methods.push_back(parseFuncDecl(std::move(memMods), true, isIface));
            }
        } else if (checkSoftKeyword("init")) {
            advance();
            if (isIface) {
                m_diag.error(previous().loc, "'init' block is not allowed in interface");
            }
            if (memMods.hasExplicitVis || memMods.isConst || memMods.isData || memMods.isMutating || memMods.isOperator || memMods.isInfix || memMods.isOverride || memMods.isSealed || memMods.isSuspend) {
                m_diag.error(previous().loc, "invalid modifier on 'init' block");
            }
            auto initBody = parseBlockExpr();
            size_t idx = td.initBlocks.size();
            td.initBlocks.push_back(std::move(initBody));
            td.initOrder.push_back(AstStructMemberItem{AstStructMemberItem::Kind::InitBlock, idx});
            expectSeparatorOrEnd("init block");
        } else if (checkSoftKeyword("constructor")) {
            SourceLoc cLoc = advance().loc;
            if (isIface || td.kind == AstTypeDeclKind::Object || td.kind == AstTypeDeclKind::Companion || td.isAnonymous) {
                m_diag.error(cLoc, "constructors are not allowed in interface, object, or companion");
            }
            AstSecondaryCtor ctor;
            ctor.loc = cLoc;
            ctor.visibility = memMods.visibility;
            ctor.annotations = std::move(memMods.annotations);
            if (memMods.isSuspend) {
                m_diag.error(cLoc, "'suspend' is not allowed on constructors");
            }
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
            td.secondaryCtors.push_back(std::move(ctor));
            expectSeparatorOrEnd("secondary constructor");
        } else if (match(TokenKind::KwVal) || match(TokenKind::KwVar)) {
            bool isValField = (previous().kind == TokenKind::KwVal);
            AstStructFieldDecl fld;
            fld.loc = previous().loc;
            fld.visibility = memMods.visibility;
            fld.isVal = isValField;
            fld.isConst = memMods.isConst;
            fld.isOverride = memMods.isOverride;
            fld.isLateinit = memMods.isLateinit;
            fld.annotations = std::move(memMods.annotations);
            if (memMods.isSuspend) {
                m_diag.error(fld.loc, "'suspend' is only allowed on functions");
            }
            if (fld.isConst) {
                if (!isValField) {
                    m_diag.error(fld.loc, "'const' can only modify 'val'");
                }
                if (fld.isLateinit) {
                    m_diag.error(fld.loc, "'lateinit' cannot be combined with 'const'");
                }
                if (td.kind != AstTypeDeclKind::Object && td.kind != AstTypeDeclKind::Companion) {
                    m_diag.error(fld.loc, "'const' is only allowed on top-level, 'object', or 'companion' 'val' declarations");
                }
            } else if (fld.isLateinit && isValField) {
                m_diag.error(fld.loc, "'lateinit' can only modify 'var'");
            }
            if (tryParseDeclReceiver(false, fld.receiverType, fld.name)) {
                fld.hasReceiver = true;
            } else {
                fld.name = parseIdentifierName("field name");
            }
            if (match(TokenKind::Colon)) {
                fld.hasTypeAnnot = true;
                fld.typeAnnot = parseTypeName();
            }
            if (match(TokenKind::Assign)) {
                fld.initExpr = parseExpr();
                if (fld.isLateinit) {
                    m_diag.error(fld.loc, "'lateinit' property cannot have an initializer");
                }
                if (fld.hasReceiver) {
                    m_diag.error(fld.loc, "extension property cannot have an initializer");
                }
            } else if (checkSoftKeyword("by")) {
                advance();
                fld.delegateExpr = parseExpr();
                if (fld.isLateinit) {
                    m_diag.error(fld.loc, "'lateinit' property cannot use delegation 'by'");
                }
                if (fld.hasReceiver) {
                    m_diag.error(fld.loc, "extension property cannot use delegation 'by'");
                }
            }
            if (fld.delegateExpr == nullptr) {
                parsePropertyAccessors(fld.name, fld.visibility, fld.isVal, fld.getter, fld.setter);
            }
            size_t idx = td.bodyFields.size();
            td.bodyFields.push_back(std::move(fld));
            td.initOrder.push_back(AstStructMemberItem{AstStructMemberItem::Kind::Field, idx});
            expectSeparatorOrEnd("property declaration");
        } else {
            m_diag.error(peek().loc, "expected type member ('val', 'var', 'fun', 'init', 'constructor', 'companion', or nested type)");
            synchronizeStmt();
        }

        skipSeparators();
        if (m_pos == before) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' at end of type body");
}

AstTypeDecl Parser::parseTypeDecl(AstTypeDeclKind kind, DeclModifiers mods, bool isFunInterface, bool isAnonymous, bool expectTrailingSep) {
    const size_t declStartPos = m_pos > 0 ? m_pos - 1 : 0;
    AstTypeDecl td;
    td.kind = kind;
    td.loc = previous().loc;
    td.visibility = mods.visibility;
    td.isData = mods.isData;
    td.isSealed = mods.isSealed;
    td.isFunInterface = isFunInterface;
    td.isAnnotation = mods.isAnnotation;
    td.isAnonymous = isAnonymous;
    td.annotations = std::move(mods.annotations);

    if (mods.isConst || mods.isMutating || mods.isOperator || mods.isInfix || mods.isInline || mods.isOverride || mods.isSuspend) {
        m_diag.error(td.loc, "invalid modifier on type declaration");
    }
    if (mods.isAnnotation && kind != AstTypeDeclKind::Class) {
        m_diag.error(td.loc, "'annotation' can only modify 'class'");
    }
    if (mods.isAnnotation && mods.isData) {
        m_diag.error(td.loc, "'annotation class' cannot be 'data'");
    }
    if (mods.isData && kind != AstTypeDeclKind::Struct && kind != AstTypeDeclKind::Class) {
        m_diag.error(td.loc, "'data' can only modify 'struct' or 'class'");
    }
    if ((mods.isSealed || isFunInterface) && kind != AstTypeDeclKind::Interface) {
        m_diag.error(td.loc, "'sealed' / 'fun' can only modify 'interface'");
    }
    if (mods.isSealed && isFunInterface) {
        m_diag.error(td.loc, "interface cannot be both 'sealed' and 'fun'");
    }

    if (kind == AstTypeDeclKind::Companion) {
        td.name = "Companion";
    } else if (isAnonymous) {
        td.name = "<anonymous>";
    } else {
        td.name = parseIdentifierName("type name");
    }

    if ((kind == AstTypeDeclKind::Struct || kind == AstTypeDeclKind::Class || kind == AstTypeDeclKind::Interface || kind == AstTypeDeclKind::Enum) && check(TokenKind::Lt)) {
        parseTypeParamList(td.typeParams);
    }

    if ((kind == AstTypeDeclKind::Struct || kind == AstTypeDeclKind::Class) && match(TokenKind::LParen)) {
        td.hasPrimaryCtor = true;
        if (!check(TokenKind::RParen)) {
            while (!isAtEnd()) {
                DeclModifiers pMods = parseDeclModifiers();
                AstParam param;
                param.annotations = std::move(pMods.annotations);
                param.isOverride = pMods.isOverride;
                param.visibility = pMods.visibility;
                param.loc = peek().loc;
                if (pMods.isSuspend) {
                    m_diag.error(param.loc, "'suspend' is not allowed on constructor parameters");
                }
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
                td.primaryParams.push_back(std::move(param));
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

    if (match(TokenKind::Colon)) {
        while (!isAtEnd()) {
            td.superInterfaces.push_back(parseTypeName());
            std::unique_ptr<AstExpr> delExpr;
            if (checkSoftKeyword("by")) {
                advance();
                bool savedDisallow = m_disallowTrailingLambda;
                m_disallowTrailingLambda = true;
                delExpr = parseExpr();
                m_disallowTrailingLambda = savedDisallow;
            }
            td.superDelegates.push_back(std::move(delExpr));
            if (!match(TokenKind::Comma)) {
                break;
            }
        }
    }

    if (checkSoftKeyword("where")) {
        parseWhereClause(td.whereConstraints);
    }

    while (check(TokenKind::Newline) && peek(1).kind == TokenKind::LBrace) {
        advance();
    }

    if (check(TokenKind::LBrace)) {
        if (kind == AstTypeDeclKind::Enum) {
            parseEnumBody(td);
        } else {
            parseTypeBody(td);
        }
    } else if (isAnonymous || kind == AstTypeDeclKind::Enum) {
        m_diag.error(peek().loc, kind == AstTypeDeclKind::Enum ? "expected '{' in enum declaration" : "expected '{' in anonymous object expression");
    }

    if (expectTrailingSep) {
        expectSeparatorOrEnd("type declaration");
    }
    td.bodyTokenHash = computeTokenRangeHash(declStartPos, m_pos);
    return td;
}

uint64_t Parser::computeTokenRangeHash(size_t startPos, size_t endPos) const {
    uint64_t h = 14695981039346656037ULL;
    auto mixByte = [&](uint8_t b) {
        h ^= static_cast<uint64_t>(b);
        h *= 1099511628211ULL;
    };
    const size_t limit = std::min(endPos, m_tokens.size());
    for (size_t i = startPos; i < limit; ++i) {
        const Token& tok = m_tokens[i];
        if (tok.kind == TokenKind::Newline || tok.kind == TokenKind::EndOfFile) {
            continue;
        }
        uint16_t k = static_cast<uint16_t>(tok.kind);
        mixByte(static_cast<uint8_t>(k & 0xFFu));
        mixByte(static_cast<uint8_t>((k >> 8u) & 0xFFu));
        for (char c : tok.text) {
            mixByte(static_cast<uint8_t>(c));
        }
        mixByte(0xFFu);
    }
    return h;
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
        if (match(TokenKind::Star)) {
            arg.isSpread = true;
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

bool Parser::looksLikeLambdaParamHeader() const {
    size_t p = 0;
    auto tokAt = [&](size_t off) -> const Token& { return peek(off); };
    while (tokAt(p).kind == TokenKind::Newline) {
        ++p;
    }
    if (tokAt(p).kind == TokenKind::Arrow) {
        return true;
    }
    auto skipSimpleType = [&](size_t& idx) -> bool {
        while (tokAt(idx).kind == TokenKind::Newline) {
            ++idx;
        }
        if (tokAt(idx).kind == TokenKind::KwSuspend) {
            ++idx;
            while (tokAt(idx).kind == TokenKind::Newline) {
                ++idx;
            }
        }
        if (tokAt(idx).kind == TokenKind::LParen) {
            int depth = 0;
            while (tokAt(idx).kind != TokenKind::EndOfFile) {
                if (tokAt(idx).kind == TokenKind::LParen) {
                    ++depth;
                } else if (tokAt(idx).kind == TokenKind::RParen) {
                    --depth;
                    if (depth == 0) {
                        ++idx;
                        break;
                    }
                }
                ++idx;
            }
            while (tokAt(idx).kind == TokenKind::Newline) {
                ++idx;
            }
            if (tokAt(idx).kind == TokenKind::Arrow) {
                ++idx;
                return true;
            }
            if (tokAt(idx).kind == TokenKind::Question) {
                ++idx;
            }
            return true;
        }
        if (tokAt(idx).kind != TokenKind::Identifier) {
            return false;
        }
        ++idx;
        while (tokAt(idx).kind == TokenKind::Dot) {
            ++idx;
            if (tokAt(idx).kind != TokenKind::Identifier) {
                return false;
            }
            ++idx;
        }
        if (tokAt(idx).kind == TokenKind::Lt) {
            int depth = 0;
            while (tokAt(idx).kind != TokenKind::EndOfFile) {
                if (tokAt(idx).kind == TokenKind::Lt) {
                    ++depth;
                } else if (tokAt(idx).kind == TokenKind::Gt) {
                    --depth;
                    if (depth == 0) {
                        ++idx;
                        break;
                    }
                }
                ++idx;
            }
        }
        while (tokAt(idx).kind == TokenKind::Question) {
            ++idx;
        }
        return true;
    };

    auto skipFullType = [&](size_t& idx) -> bool {
        if (!skipSimpleType(idx)) {
            return false;
        }
        while (tokAt(idx - 1).kind == TokenKind::Arrow) {
            if (!skipSimpleType(idx)) {
                return false;
            }
        }
        return true;
    };

    while (true) {
        while (tokAt(p).kind == TokenKind::Newline) {
            ++p;
        }
        if (tokAt(p).kind == TokenKind::Arrow) {
            return true;
        }
        if (tokAt(p).kind == TokenKind::LParen) {
            ++p;
            while (tokAt(p).kind != TokenKind::EndOfFile && tokAt(p).kind != TokenKind::RParen) {
                while (tokAt(p).kind == TokenKind::Newline) {
                    ++p;
                }
                if (tokAt(p).kind == TokenKind::RParen) {
                    break;
                }
                if (tokAt(p).kind != TokenKind::Identifier) {
                    return false;
                }
                ++p;
                if (tokAt(p).kind == TokenKind::Colon) {
                    ++p;
                    if (!skipFullType(p)) {
                        return false;
                    }
                }
                while (tokAt(p).kind == TokenKind::Newline) {
                    ++p;
                }
                if (tokAt(p).kind == TokenKind::Comma) {
                    ++p;
                } else {
                    break;
                }
            }
            if (tokAt(p).kind != TokenKind::RParen) {
                return false;
            }
            ++p;
            if (tokAt(p).kind == TokenKind::Colon) {
                ++p;
                if (!skipFullType(p)) {
                    return false;
                }
            }
        } else if (tokAt(p).kind == TokenKind::Identifier) {
            ++p;
            if (tokAt(p).kind == TokenKind::Colon) {
                ++p;
                if (!skipFullType(p)) {
                    return false;
                }
            }
        } else {
            return false;
        }

        while (tokAt(p).kind == TokenKind::Newline) {
            ++p;
        }
        if (tokAt(p).kind == TokenKind::Arrow) {
            return true;
        }
        if (tokAt(p).kind == TokenKind::Comma) {
            ++p;
            continue;
        }
        return false;
    }
}

std::unique_ptr<AstExpr> Parser::parseLambdaExpr(std::string label) {
    auto lam = std::make_unique<AstExpr>();
    lam->kind = AstExpr::Kind::Lambda;
    lam->loc = peek().loc;
    lam->label = std::move(label);
    expect(TokenKind::LBrace, "expected '{'");
    skipSeparators();

    if (looksLikeLambdaParamHeader()) {
        lam->hasExplicitArrow = true;
        while (!isAtEnd() && !check(TokenKind::Arrow)) {
            if (match(TokenKind::LParen)) {
                AstLambdaParam lp;
                lp.loc = previous().loc;
                lp.isDestructure = true;
                while (!isAtEnd() && !check(TokenKind::RParen)) {
                    while (match(TokenKind::Newline)) {
                    }
                    if (check(TokenKind::RParen)) {
                        break;
                    }
                    AstDestructureItem di;
                    di.loc = peek().loc;
                    di.name = parseIdentifierName("lambda destructured parameter name");
                    di.isWildcard = (di.name == "_");
                    if (match(TokenKind::Colon)) {
                        di.hasTypeAnnot = true;
                        di.typeAnnot = parseTypeName();
                    }
                    lp.destructureItems.push_back(std::move(di));
                    while (match(TokenKind::Newline)) {
                    }
                    if (!match(TokenKind::Comma)) {
                        break;
                    }
                }
                expect(TokenKind::RParen, "expected ')' after destructured lambda parameter");
                if (match(TokenKind::Colon)) {
                    lp.hasTypeAnnot = true;
                    lp.typeAnnot = parseTypeName();
                }
                lam->lambdaParams.push_back(std::move(lp));
            } else {
                AstLambdaParam lp;
                lp.loc = peek().loc;
                lp.name = parseIdentifierName("lambda parameter name");
                if (match(TokenKind::Colon)) {
                    lp.hasTypeAnnot = true;
                    lp.typeAnnot = parseTypeName();
                }
                lam->lambdaParams.push_back(std::move(lp));
            }
            while (match(TokenKind::Newline)) {
            }
            if (match(TokenKind::Comma)) {
                while (match(TokenKind::Newline)) {
                }
                if (check(TokenKind::Arrow)) {
                    break;
                }
            } else {
                break;
            }
        }
        expect(TokenKind::Arrow, "expected '->' after lambda parameters");
        skipSeparators();
    }

    auto blk = std::make_unique<AstExpr>();
    blk->kind = AstExpr::Kind::Block;
    blk->loc = peek().loc;
    parseBlockBodyInto(*blk);
    lam->lambdaBody = std::move(blk);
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
    if (looksLikeLocalDecl()) {
        DeclModifiers mods = parseDeclModifiers();
        if (!mods.hasExplicitVis) {
            mods.visibility = AstVisibility::Internal;
        }
        if (match(TokenKind::KwVal) || match(TokenKind::KwVar)) {
            bool isValVar = (previous().kind == TokenKind::KwVal);
            auto stmt = parseVarOrDestructureStmt(isValVar, mods.isLateinit);
            stmt->annotations = std::move(mods.annotations);
            if (mods.isLateinit && stmt->kind == AstStmt::Kind::VarDecl && isValVar) {
                m_diag.error(stmt->loc, "'lateinit' can only modify 'var'");
            }
            if (mods.isSuspend) {
                m_diag.error(stmt->loc, "'suspend' is only allowed on functions");
            }
            return stmt;
        }
        if (match(TokenKind::KwFun)) {
            if (match(TokenKind::KwInterface)) {
                auto stmt = std::make_unique<AstStmt>();
                stmt->kind = AstStmt::Kind::LocalType;
                stmt->localType = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Interface, std::move(mods), true, false, false));
                stmt->loc = stmt->localType->loc;
                return stmt;
            }
            auto stmt = std::make_unique<AstStmt>();
            stmt->kind = AstStmt::Kind::LocalFunc;
            stmt->localFunc = std::make_unique<AstFuncDecl>(parseFuncDecl(std::move(mods), false));
            stmt->loc = stmt->localFunc->loc;
            return stmt;
        }
        if (match(TokenKind::KwClass)) {
            auto stmt = std::make_unique<AstStmt>();
            stmt->kind = AstStmt::Kind::LocalType;
            stmt->localType = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Class, std::move(mods), false, false, false));
            stmt->loc = stmt->localType->loc;
            return stmt;
        }
        if (match(TokenKind::KwStruct)) {
            auto stmt = std::make_unique<AstStmt>();
            stmt->kind = AstStmt::Kind::LocalType;
            stmt->localType = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Struct, std::move(mods), false, false, false));
            stmt->loc = stmt->localType->loc;
            return stmt;
        }
        if (match(TokenKind::KwEnum)) {
            auto stmt = std::make_unique<AstStmt>();
            stmt->kind = AstStmt::Kind::LocalType;
            stmt->localType = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Enum, std::move(mods), false, false, false));
            stmt->loc = stmt->localType->loc;
            return stmt;
        }
        if (match(TokenKind::KwInterface)) {
            auto stmt = std::make_unique<AstStmt>();
            stmt->kind = AstStmt::Kind::LocalType;
            stmt->localType = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Interface, std::move(mods), false, false, false));
            stmt->loc = stmt->localType->loc;
            return stmt;
        }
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
        if (check(TokenKind::LBrace)) {
            auto lam = parseLambdaExpr(std::move(label));
            auto stmt = std::make_unique<AstStmt>();
            stmt->kind = AstStmt::Kind::Expr;
            stmt->loc = lam->loc;
            stmt->expr = parsePostfix(std::move(lam));
            return stmt;
        }
        m_diag.error(peek().loc, "label can only precede 'while', 'do', 'for', or a lambda '{ ... }'");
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

std::unique_ptr<AstStmt> Parser::parseVarOrDestructureStmt(bool isVal, bool isLateinit) {
    SourceLoc kwLoc = previous().loc;
    if (match(TokenKind::LParen)) {
        if (isLateinit) {
            m_diag.error(kwLoc, "'lateinit' cannot be used on destructuring declaration");
        }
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
    stmt->isLateinit = isLateinit;
    stmt->varName = parseIdentifierName("variable name");

    if (match(TokenKind::Colon)) {
        stmt->hasTypeAnnot = true;
        stmt->typeAnnot = parseTypeName();
    } else if (isLateinit) {
        m_diag.error(stmt->loc, "'lateinit' variable must specify an explicit type");
    }

    if (match(TokenKind::Assign)) {
        stmt->initExpr = parseExpr();
        if (isLateinit) {
            m_diag.error(stmt->loc, "'lateinit' variable cannot have an initializer");
        }
    } else if (checkSoftKeyword("by")) {
        advance();
        stmt->delegateExpr = parseExpr();
        if (isLateinit) {
            m_diag.error(stmt->loc, "'lateinit' variable cannot use delegation 'by'");
        }
    } else if (!isLateinit) {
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
        if (offset == 0 && (m_pos == 0 || t0.loc.line == previous().loc.line)) {
            if (isKnownInfixOp(t0)) {
                outOp = BinaryOp::Infix;
                outInfix = t0.text;
                return 7;
            }
            // 同行用户中缀函数调用（排除紧跟在属性初始化后的 get/set 访问器）
            const Token& nextTok = peek(offset + 1);
            bool looksLikeAccessor = ((t0.text == "get" || t0.text == "set") && nextTok.kind == TokenKind::LParen);
            if (!looksLikeAccessor && nextTok.kind != TokenKind::EndOfFile && nextTok.kind != TokenKind::Newline && nextTok.kind != TokenKind::Semicolon && nextTok.kind != TokenKind::Comma && nextTok.kind != TokenKind::RParen &&
                nextTok.kind != TokenKind::RBracket && nextTok.kind != TokenKind::RBrace && nextTok.kind != TokenKind::Colon && nextTok.kind != TokenKind::Assign && nextTok.kind != TokenKind::Arrow) {
                outOp = BinaryOp::Infix;
                outInfix = t0.text;
                return 7;
            }
        }
        return 0;
    case TokenKind::QuestionColon:
        outOp = BinaryOp::Elvis;
        return 6;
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
        outOp = BinaryOp::RefEq;
        return 3;
    case TokenKind::NeqEqEq:
        outOp = BinaryOp::RefNeq;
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
        if (check(TokenKind::KwAs) && 11 >= minPrec) {
            Token asTok = advance();
            bool isSafe = match(TokenKind::Question);
            AstTypeName tn = parseTypeName();
            auto castNode = std::make_unique<AstExpr>();
            castNode->kind = AstExpr::Kind::TypeCast;
            castNode->loc = asTok.loc;
            castNode->lhs = std::move(left);
            castNode->isSafeCast = isSafe;
            castNode->targetType = std::move(tn);
            left = std::move(castNode);
            continue;
        }
        if ((check(TokenKind::KwIs) || (check(TokenKind::Bang) && peek(1).kind == TokenKind::KwIs)) && 5 >= minPrec) {
            bool isNeg = match(TokenKind::Bang);
            Token isTok = advance();
            AstTypeName tn = parseTypeName();
            auto chkNode = std::make_unique<AstExpr>();
            chkNode->kind = AstExpr::Kind::TypeCheck;
            chkNode->loc = isTok.loc;
            chkNode->lhs = std::move(left);
            chkNode->isNegatedCheck = isNeg;
            chkNode->targetType = std::move(tn);
            left = std::move(chkNode);
            continue;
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
        unary->operand = parsePrec(12);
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

bool Parser::tryParseGenericCallTypeArgs(std::vector<AstTypeName>& outTypeArgs) {
    size_t savedPos = m_pos;
    size_t savedDiagCount = m_diag.items().size();
    if (!match(TokenKind::Lt)) {
        return false;
    }
    std::vector<AstTypeName> parsed;
    while (!isAtEnd() && !check(TokenKind::Gt)) {
        parsed.push_back(parseTypeName());
        if (m_diag.items().size() != savedDiagCount) {
            m_pos = savedPos;
            m_diag.truncate(savedDiagCount);
            return false;
        }
        if (!match(TokenKind::Comma)) {
            break;
        }
    }
    if (parsed.empty() || !match(TokenKind::Gt)) {
        m_pos = savedPos;
        m_diag.truncate(savedDiagCount);
        return false;
    }
    bool followedByCallOrRef = check(TokenKind::LParen) || check(TokenKind::ColonColon) || (!m_disallowTrailingLambda && check(TokenKind::LBrace));
    if (!followedByCallOrRef) {
        m_pos = savedPos;
        m_diag.truncate(savedDiagCount);
        return false;
    }
    outTypeArgs = std::move(parsed);
    return true;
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

        if (match(TokenKind::QuestionDot)) {
            SourceLoc dotLoc = previous().loc;
            std::string memName = parseIdentifierName("member name");
            auto mem = std::make_unique<AstExpr>();
            mem->kind = AstExpr::Kind::SafeMemberAccess;
            mem->loc = dotLoc;
            mem->object = std::move(base);
            mem->name = std::move(memName);
            base = std::move(mem);
            continue;
        }

        if (match(TokenKind::ColonColon)) {
            SourceLoc opLoc = previous().loc;
            std::string memName = parseIdentifierName("member name after '::'");
            auto ref = std::make_unique<AstExpr>();
            ref->kind = AstExpr::Kind::FuncRef;
            ref->loc = opLoc;
            ref->hasQualifier = true;
            ref->object = std::move(base);
            ref->name = std::move(memName);
            base = std::move(ref);
            continue;
        }

        if (match(TokenKind::BangBang)) {
            SourceLoc opLoc = previous().loc;
            auto node = std::make_unique<AstExpr>();
            node->kind = AstExpr::Kind::NullAssert;
            node->loc = opLoc;
            node->operand = std::move(base);
            base = std::move(node);
            continue;
        }

        if (match(TokenKind::Question)) {
            SourceLoc opLoc = previous().loc;
            auto node = std::make_unique<AstExpr>();
            node->kind = AstExpr::Kind::Propagate;
            node->loc = opLoc;
            node->operand = std::move(base);
            base = std::move(node);
            continue;
        }

        if (match(TokenKind::LBracket)) {
            SourceLoc brLoc = previous().loc;
            std::vector<std::unique_ptr<AstExpr>> idxArgs;
            if (!check(TokenKind::RBracket)) {
                while (!isAtEnd()) {
                    idxArgs.push_back(parseExpr());
                    if (!match(TokenKind::Comma)) {
                        break;
                    }
                    if (check(TokenKind::RBracket)) {
                        break;
                    }
                }
            }
            if (idxArgs.empty()) {
                m_diag.error(brLoc, "index expression requires at least one argument");
            }
            expect(TokenKind::RBracket, "expected ']' after index expression");
            auto acc = std::make_unique<AstExpr>();
            acc->kind = AstExpr::Kind::IndexAccess;
            acc->loc = brLoc;
            acc->object = std::move(base);
            if (idxArgs.size() == 1) {
                acc->indexExpr = std::move(idxArgs[0]);
            } else {
                acc->indexArgs = std::move(idxArgs);
            }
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
                if (!m_disallowTrailingLambda && check(TokenKind::LBrace)) {
                    call->trailingLambda = parseLambdaExpr("");
                }
                base = std::move(call);
                continue;
            }
        }

        if ((base->kind == AstExpr::Kind::Ident || base->kind == AstExpr::Kind::MemberAccess || base->kind == AstExpr::Kind::SafeMemberAccess) && check(TokenKind::Lt)) {
            std::vector<AstTypeName> typeArgs;
            if (tryParseGenericCallTypeArgs(typeArgs)) {
                if (match(TokenKind::ColonColon)) {
                    SourceLoc opLoc = previous().loc;
                    std::string memName = parseIdentifierName("member name after '::'");
                    auto ref = std::make_unique<AstExpr>();
                    ref->kind = AstExpr::Kind::FuncRef;
                    ref->loc = opLoc;
                    ref->hasQualifier = true;
                    ref->object = std::move(base);
                    ref->funcRefTypeArgs = std::move(typeArgs);
                    ref->name = std::move(memName);
                    base = std::move(ref);
                    continue;
                }
                auto call = std::make_unique<AstExpr>();
                call->kind = AstExpr::Kind::Call;
                call->loc = base->loc;
                call->callee = std::move(base);
                call->callTypeArgs = std::move(typeArgs);
                if (match(TokenKind::LParen)) {
                    bool savedDisallow = m_disallowTrailingLambda;
                    m_disallowTrailingLambda = false;
                    parseCallArgs(call->callArgs);
                    m_disallowTrailingLambda = savedDisallow;
                    expect(TokenKind::RParen, "expected ')' after call arguments");
                }
                if (!m_disallowTrailingLambda && check(TokenKind::LBrace)) {
                    call->trailingLambda = parseLambdaExpr("");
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
            bool savedDisallow = m_disallowTrailingLambda;
            m_disallowTrailingLambda = false;
            parseCallArgs(call->callArgs);
            m_disallowTrailingLambda = savedDisallow;
            expect(TokenKind::RParen, "expected ')' after call arguments");
            if (!m_disallowTrailingLambda && check(TokenKind::LBrace)) {
                call->trailingLambda = parseLambdaExpr("");
            }
            base = std::move(call);
            continue;
        }

        if (!m_disallowTrailingLambda && (base->kind == AstExpr::Kind::Ident || base->kind == AstExpr::Kind::MemberAccess || base->kind == AstExpr::Kind::SafeMemberAccess) && check(TokenKind::LBrace)) {
            auto call = std::make_unique<AstExpr>();
            call->kind = AstExpr::Kind::Call;
            call->loc = base->loc;
            call->callee = std::move(base);
            call->trailingLambda = parseLambdaExpr("");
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
    if (match(TokenKind::KwNull)) {
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::NullLit;
        node->loc = previous().loc;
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
    if (match(TokenKind::KwThis)) {
        Token thisTok = previous();
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::This;
        node->loc = thisTok.loc;
        if (check(TokenKind::At) && thisTok.loc.offset + thisTok.loc.length == peek().loc.offset) {
            advance(); // '@'
            node->name = parseIdentifierName("label after 'this@'");
        }
        return node;
    }
    if (match(TokenKind::KwObject)) {
        SourceLoc oLoc = previous().loc;
        DeclModifiers emptyMods;
        emptyMods.visibility = AstVisibility::Internal;
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::ObjectExpr;
        node->loc = oLoc;
        node->objectDecl = std::make_unique<AstTypeDecl>(parseTypeDecl(AstTypeDeclKind::Object, std::move(emptyMods), false, true, false));
        return node;
    }
    if (match(TokenKind::ColonColon)) {
        SourceLoc opLoc = previous().loc;
        std::string fnName = parseIdentifierName("function name after '::'");
        auto node = std::make_unique<AstExpr>();
        node->kind = AstExpr::Kind::FuncRef;
        node->loc = opLoc;
        node->hasQualifier = false;
        node->name = std::move(fnName);
        return node;
    }
    if (check(TokenKind::Identifier) && peek(1).kind == TokenKind::At && peek(0).loc.offset + peek(0).loc.length == peek(1).loc.offset) {
        std::string label = advance().text;
        advance(); // '@'
        while (match(TokenKind::Newline)) {
        }
        if (check(TokenKind::LBrace)) {
            return parseLambdaExpr(std::move(label));
        }
        m_diag.error(peek().loc, "expected '{' after label '@'");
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
        return parseLambdaExpr("");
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
                } else if (match(TokenKind::KwIs)) {
                    cond.kind = AstWhenCondition::Kind::IsType;
                    cond.typeAnnot = parseTypeName();
                } else if (check(TokenKind::Bang) && peek(1).kind == TokenKind::KwIs) {
                    advance();
                    advance();
                    cond.kind = AstWhenCondition::Kind::NotIsType;
                    cond.typeAnnot = parseTypeName();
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

void Parser::parseBlockBodyInto(AstExpr& block) {
    while (!isAtEnd() && !check(TokenKind::RBrace)) {
        size_t before = m_pos;
        auto stmt = parseStmt();
        if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
            m_diag.error(peek().loc, "'++' and '--' can only be used as statements, not expressions");
            advance();
        }
        bool hasSep = check(TokenKind::Newline) || check(TokenKind::Semicolon) || (m_pos > 0 && previous().kind == TokenKind::Gt && peek().loc.line > previous().loc.line);
        if (!hasSep && !check(TokenKind::RBrace) && !isAtEnd()) {
            m_diag.error(peek().loc, "expected newline, ';', or '}' after statement");
            synchronizeStmt();
        }
        skipSeparators();

        if (check(TokenKind::RBrace) && stmt->kind == AstStmt::Kind::Expr) {
            block.tailExpr = std::move(stmt->expr);
        } else {
            block.stmts.push_back(std::move(stmt));
        }

        if (m_pos == before) {
            advance();
        }
    }

    expect(TokenKind::RBrace, "expected '}'");
}

std::unique_ptr<AstExpr> Parser::parseBlockExpr() {
    auto block = std::make_unique<AstExpr>();
    block->kind = AstExpr::Kind::Block;
    block->loc = peek().loc;
    expect(TokenKind::LBrace, "expected '{'");
    skipSeparators();
    parseBlockBodyInto(*block);
    return block;
}

std::unique_ptr<AstExpr> Parser::parseReturnExpr() {
    auto node = std::make_unique<AstExpr>();
    node->kind = AstExpr::Kind::Return;
    node->loc = previous().loc;
    if (check(TokenKind::At) && previous().loc.offset + previous().loc.length == peek().loc.offset) {
        advance();
        node->targetLabel = parseIdentifierName("return label");
    }

    if (!check(TokenKind::Newline) && !check(TokenKind::Semicolon) && !check(TokenKind::RBrace) && !check(TokenKind::RParen) && !check(TokenKind::KwElse) && !check(TokenKind::TemplateExprEnd) && !isAtEnd()) {
        node->returnValue = parseExpr();
    }
    return node;
}

} // namespace yk
