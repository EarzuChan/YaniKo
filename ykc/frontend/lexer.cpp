#include "frontend/lexer.hpp"

#include <cctype>
#include <limits>
#include <unordered_map>

namespace yk {

namespace {

const std::unordered_map<std::string, TokenKind>& keywordMap() {
    static const std::unordered_map<std::string, TokenKind> map = {
        {"fun", TokenKind::KwFun},
        {"val", TokenKind::KwVal},
        {"var", TokenKind::KwVar},
        {"const", TokenKind::KwConst},
        {"struct", TokenKind::KwStruct},
        {"class", TokenKind::KwClass},
        {"enum", TokenKind::KwEnum},
        {"interface", TokenKind::KwInterface},
        {"object", TokenKind::KwObject},
        {"companion", TokenKind::KwCompanion},
        {"typealias", TokenKind::KwTypealias},
        {"namespace", TokenKind::KwNamespace},
        {"import", TokenKind::KwImport},
        {"if", TokenKind::KwIf},
        {"else", TokenKind::KwElse},
        {"when", TokenKind::KwWhen},
        {"for", TokenKind::KwFor},
        {"in", TokenKind::KwIn},
        {"while", TokenKind::KwWhile},
        {"break", TokenKind::KwBreak},
        {"continue", TokenKind::KwContinue},
        {"return", TokenKind::KwReturn},
        {"defer", TokenKind::KwDefer},
        {"is", TokenKind::KwIs},
        {"as", TokenKind::KwAs},
        {"null", TokenKind::KwNull},
        {"true", TokenKind::KwTrue},
        {"false", TokenKind::KwFalse},
        {"this", TokenKind::KwThis},

        {"try", TokenKind::KwTry},
        {"catch", TokenKind::KwCatch},
        {"throw", TokenKind::KwThrow},
        {"finally", TokenKind::KwFinally},
        {"super", TokenKind::KwSuper},
        {"open", TokenKind::KwOpen},
        {"abstract", TokenKind::KwAbstract},
        {"reified", TokenKind::KwReified},
        {"suspend", TokenKind::KwSuspend},
        {"yield", TokenKind::KwYield},
        {"async", TokenKind::KwAsync},
        {"await", TokenKind::KwAwait},
        {"protected", TokenKind::KwProtected},
        {"new", TokenKind::KwNew},
        {"unsafe", TokenKind::KwUnsafe},
    };
    return map;
}

bool isAsciiAlpha(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool isAsciiDigit(char ch) {
    return ch >= '0' && ch <= '9';
}

bool isHexDigit(char ch) {
    return isAsciiDigit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

bool isIdentStart(char ch) {
    return isAsciiAlpha(ch) || ch == '_';
}

bool isIdentContinue(char ch) {
    return isIdentStart(ch) || isAsciiDigit(ch);
}

} // namespace

Lexer::Lexer(std::string source, DiagnosticEngine& diag) : m_source(std::move(source)), m_diag(diag) {
    // LANG 2 规定源文件必须为 UTF-8 无 BOM
    if (m_source.size() >= 3 && static_cast<unsigned char>(m_source[0]) == 0xEF && static_cast<unsigned char>(m_source[1]) == 0xBB && static_cast<unsigned char>(m_source[2]) == 0xBF) {
        m_diag.error(SourceLoc{1, 1, 0, 3}, "UTF-8 BOM is not allowed in .yk source files");
        m_pos = 3;
    }
}

bool Lexer::isAtEnd() const {
    return m_pos >= m_source.size();
}

char Lexer::peek(size_t ahead) const {
    if (m_pos + ahead >= m_source.size()) {
        return '\0';
    }
    return m_source[m_pos + ahead];
}

char Lexer::advance() {
    char ch = m_source[m_pos++];
    if (ch == '\n') {
        ++m_line;
        m_col = 1;
    } else {
        ++m_col;
    }
    return ch;
}

void Lexer::skipSpacesAndComments(bool& sawLineBreak) {
    while (!isAtEnd()) {
        char ch = peek();
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            advance();
        } else if (ch == '\n') {
            sawLineBreak = true;
            advance();
        } else if (ch == '/' && peek(1) == '/') {
            while (!isAtEnd() && peek() != '\n') {
                advance();
            }
        } else if (ch == '/' && peek(1) == '*') {
            uint32_t startLine = m_line;
            uint32_t startCol = m_col;
            uint32_t startOff = static_cast<uint32_t>(m_pos);
            advance();
            advance();
            int depth = 1;
            while (!isAtEnd() && depth > 0) {
                if (peek() == '/' && peek(1) == '*') {
                    advance();
                    advance();
                    ++depth;
                } else if (peek() == '*' && peek(1) == '/') {
                    advance();
                    advance();
                    --depth;
                } else {
                    if (peek() == '\n') {
                        sawLineBreak = true;
                    }
                    advance();
                }
            }
            if (depth > 0) {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "unterminated block comment");
            }
        } else {
            break;
        }
    }
}

Token Lexer::makeToken(TokenKind kind, uint32_t startOffset, uint32_t startLine, uint32_t startCol, std::string text) {
    Token tok;
    tok.kind = kind;
    tok.loc = SourceLoc{startLine, startCol, startOffset, static_cast<uint32_t>(m_pos - startOffset)};
    tok.text = std::move(text);
    return tok;
}

Token Lexer::lexIdentifierOrKeyword() {
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;
    while (!isAtEnd() && isIdentContinue(peek())) {
        advance();
    }
    std::string text = m_source.substr(startOff, m_pos - startOff);
    const auto& kw = keywordMap();
    auto it = kw.find(text);
    if (it != kw.end()) {
        return makeToken(it->second, startOff, startLine, startCol, std::move(text));
    }
    return makeToken(TokenKind::Identifier, startOff, startLine, startCol, std::move(text));
}

Token Lexer::lexNumber() {
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;

    bool isFloat = false;
    uint64_t base = 10;
    size_t digitStart = m_pos;

    if (peek() == '.') {
        isFloat = true;
        advance();
        while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
            advance();
        }
    } else if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        base = 16;
        advance();
        advance();
        digitStart = m_pos;
        if (!isHexDigit(peek())) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "expected hexadecimal digits after '0x'");
        }
        while (!isAtEnd() && (isHexDigit(peek()) || peek() == '_')) {
            advance();
        }
    } else if (peek() == '0' && (peek(1) == 'b' || peek(1) == 'B')) {
        base = 2;
        advance();
        advance();
        digitStart = m_pos;
        if (peek() != '0' && peek() != '1') {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "expected binary digits after '0b'");
        }
        while (!isAtEnd() && (peek() == '0' || peek() == '1' || peek() == '_')) {
            advance();
        }
    } else {
        if (peek() == '0' && (isAsciiDigit(peek(1)) || peek(1) == '_')) {
            // 检查是否为非法的八进制整数字面量（若是 0.x 或 0e 则是合法浮点）
            size_t scan = m_pos + 1;
            while (scan < m_source.size() && (isAsciiDigit(m_source[scan]) || m_source[scan] == '_')) {
                ++scan;
            }
            bool looksLikeFloat =
                (scan < m_source.size() && ((m_source[scan] == '.' && scan + 1 < m_source.size() && isAsciiDigit(m_source[scan + 1])) || m_source[scan] == 'e' || m_source[scan] == 'E' || m_source[scan] == 'f' || m_source[scan] == 'F'));
            if (!looksLikeFloat) {
                m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(scan - startOff)}, "octal integer literals are not supported");
            }
        }
        while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
            advance();
        }
        if (peek() == '.' && isAsciiDigit(peek(1))) {
            isFloat = true;
            advance();
            while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
                advance();
            }
        }
    }

    if (base == 10 && (peek() == 'e' || peek() == 'E')) {
        isFloat = true;
        advance();
        if (peek() == '+' || peek() == '-') {
            advance();
        }
        if (!isAsciiDigit(peek())) {
            m_diag.error(SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 1}, "expected exponent digits in float literal");
        }
        while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
            advance();
        }
    }

    if (base == 10 && (peek() == 'f' || peek() == 'F')) {
        isFloat = true;
        advance();
    }

    if (isFloat) {
        std::string text = m_source.substr(startOff, m_pos - startOff);
        return makeToken(TokenKind::FloatLit, startOff, startLine, startCol, std::move(text));
    }

    // 校验下划线位置并计算无符号数值
    size_t numEnd = m_pos;
    if (numEnd > digitStart && m_source[numEnd - 1] == '_') {
        m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(numEnd - startOff)}, "trailing '_' is not allowed in number literal");
    }

    uint64_t val = 0;
    bool overflow = false;
    for (size_t i = digitStart; i < numEnd; ++i) {
        char ch = m_source[i];
        if (ch == '_') {
            continue;
        }
        uint64_t digit = 0;
        if (ch >= '0' && ch <= '9') {
            digit = static_cast<uint64_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            digit = static_cast<uint64_t>(10 + ch - 'a');
        } else if (ch >= 'A' && ch <= 'F') {
            digit = static_cast<uint64_t>(10 + ch - 'A');
        }
        if (val > (std::numeric_limits<uint64_t>::max() - digit) / base) {
            overflow = true;
        } else {
            val = val * base + digit;
        }
    }

    // 整数后缀：L / u / U / uL / UL（不允许小写 l）
    IntSuffix suffix = IntSuffix::None;
    if (peek() == 'u' || peek() == 'U') {
        advance();
        if (peek() == 'L') {
            advance();
            suffix = IntSuffix::UnsignedLong;
        } else if (peek() == 'l') {
            advance();
            m_diag.error(SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos - 1), 1}, "lowercase 'l' integer suffix is not allowed; use 'L'");
            suffix = IntSuffix::UnsignedLong;
        } else {
            suffix = IntSuffix::Unsigned;
        }
    } else if (peek() == 'L') {
        advance();
        suffix = IntSuffix::Long;
    } else if (peek() == 'l') {
        advance();
        m_diag.error(SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos - 1), 1}, "lowercase 'l' integer suffix is not allowed; use 'L'");
        suffix = IntSuffix::Long;
    }

    std::string text = m_source.substr(startOff, m_pos - startOff);
    Token tok = makeToken(TokenKind::IntLit, startOff, startLine, startCol, std::move(text));
    tok.intValue = val;
    tok.intSuffix = suffix;
    tok.intOverflow = overflow;
    return tok;
}

Token Lexer::lexChar() {
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;
    advance(); // '\''
    while (!isAtEnd() && peek() != '\'' && peek() != '\n') {
        if (peek() == '\\' && peek(1) != '\0') {
            advance();
        }
        advance();
    }
    if (peek() == '\'') {
        advance();
    } else {
        m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unterminated character literal");
    }
    return makeToken(TokenKind::CharLit, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
}

Token Lexer::lexRawString() {
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;
    advance();
    advance();
    advance();
    while (!isAtEnd()) {
        if (peek() == '"' && peek(1) == '"' && peek(2) == '"') {
            advance();
            advance();
            advance();
            return makeToken(TokenKind::StringLit, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
        }
        advance();
    }
    m_diag.error(SourceLoc{startLine, startCol, startOff, 3}, "unterminated raw string literal");
    return makeToken(TokenKind::StringLit, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
}

Token Lexer::lexString() {
    if (peek() == '"' && peek(1) == '"' && peek(2) == '"') {
        return lexRawString();
    }
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;
    advance(); // '"'
    while (!isAtEnd() && peek() != '"' && peek() != '\n') {
        if (peek() == '\\' && peek(1) != '\0') {
            advance();
        }
        advance();
    }
    if (peek() == '"') {
        advance();
    } else {
        m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unterminated string literal");
    }
    return makeToken(TokenKind::StringLit, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
}

bool Lexer::continuesAtLineEnd(TokenKind kind) {
    switch (kind) {
    case TokenKind::Plus:
    case TokenKind::Minus:
    case TokenKind::Star:
    case TokenKind::Slash:
    case TokenKind::Percent:
    case TokenKind::Eq:
    case TokenKind::Neq:
    case TokenKind::EqEqEq:
    case TokenKind::NeqEqEq:
    case TokenKind::Lt:
    case TokenKind::Le:
    case TokenKind::Gt:
    case TokenKind::Ge:
    case TokenKind::AndAnd:
    case TokenKind::OrOr:
    case TokenKind::QuestionColon:
    case TokenKind::DotDot:
    case TokenKind::DotDotLt:
    case TokenKind::KwAs:
    case TokenKind::KwIs:
    case TokenKind::KwIn:
    case TokenKind::Comma:
    case TokenKind::Assign:
    case TokenKind::PlusAssign:
    case TokenKind::MinusAssign:
    case TokenKind::StarAssign:
    case TokenKind::SlashAssign:
    case TokenKind::PercentAssign:
    case TokenKind::Arrow:
    case TokenKind::Dot:
    case TokenKind::QuestionDot:
        return true;
    default:
        return false;
    }
}

bool Lexer::continuesAtNextLineStart(TokenKind kind) {
    switch (kind) {
    case TokenKind::Dot:
    case TokenKind::QuestionDot:
    case TokenKind::QuestionColon:
    case TokenKind::AndAnd:
    case TokenKind::OrOr:
        return true;
    default:
        return false;
    }
}

std::vector<Token> Lexer::applyContinuationRules(const std::vector<Token>& raw) {
    std::vector<Token> out;
    out.reserve(raw.size());

    // '(' 与 '[' 内部自动忽略换行；'{' 内部语句仍以换行分隔
    std::vector<char> bracketStack;

    for (size_t i = 0; i < raw.size(); ++i) {
        const Token& tok = raw[i];
        if (tok.kind == TokenKind::Newline) {
            if (!bracketStack.empty() && (bracketStack.back() == '(' || bracketStack.back() == '[')) {
                continue;
            }
            if (out.empty() || out.back().kind == TokenKind::Newline) {
                continue;
            }
            if (continuesAtLineEnd(out.back().kind)) {
                continue;
            }
            if (i + 1 < raw.size() && continuesAtNextLineStart(raw[i + 1].kind)) {
                continue;
            }
            out.push_back(tok);
            continue;
        }

        if (tok.kind == TokenKind::LParen) {
            bracketStack.push_back('(');
        } else if (tok.kind == TokenKind::LBracket) {
            bracketStack.push_back('[');
        } else if (tok.kind == TokenKind::LBrace) {
            bracketStack.push_back('{');
        } else if (tok.kind == TokenKind::RParen || tok.kind == TokenKind::RBracket || tok.kind == TokenKind::RBrace) {
            if (!bracketStack.empty()) {
                bracketStack.pop_back();
            }
        }
        out.push_back(tok);
    }

    while (!out.empty() && out.back().kind == TokenKind::Newline) {
        out.pop_back();
    }
    return out;
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> raw;
    while (true) {
        bool sawLineBreak = false;
        skipSpacesAndComments(sawLineBreak);
        if (sawLineBreak && !raw.empty() && raw.back().kind != TokenKind::Newline) {
            Token nl;
            nl.kind = TokenKind::Newline;
            nl.loc = SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 0};
            raw.push_back(std::move(nl));
        }

        if (isAtEnd()) {
            break;
        }

        uint32_t startOff = static_cast<uint32_t>(m_pos);
        uint32_t startLine = m_line;
        uint32_t startCol = m_col;
        char ch = peek();

        if (isIdentStart(ch)) {
            raw.push_back(lexIdentifierOrKeyword());
            continue;
        }

        if (isAsciiDigit(ch) || (ch == '.' && isAsciiDigit(peek(1)))) {
            raw.push_back(lexNumber());
            continue;
        }

        if (ch == '\'') {
            raw.push_back(lexChar());
            continue;
        }

        if (ch == '"') {
            raw.push_back(lexString());
            continue;
        }

        advance();
        switch (ch) {
        case '(':
            raw.push_back(makeToken(TokenKind::LParen, startOff, startLine, startCol, "("));
            break;
        case ')':
            raw.push_back(makeToken(TokenKind::RParen, startOff, startLine, startCol, ")"));
            break;
        case '[':
            raw.push_back(makeToken(TokenKind::LBracket, startOff, startLine, startCol, "["));
            break;
        case ']':
            raw.push_back(makeToken(TokenKind::RBracket, startOff, startLine, startCol, "]"));
            break;
        case '{':
            raw.push_back(makeToken(TokenKind::LBrace, startOff, startLine, startCol, "{"));
            break;
        case '}':
            raw.push_back(makeToken(TokenKind::RBrace, startOff, startLine, startCol, "}"));
            break;
        case ',':
            raw.push_back(makeToken(TokenKind::Comma, startOff, startLine, startCol, ","));
            break;
        case ';':
            raw.push_back(makeToken(TokenKind::Semicolon, startOff, startLine, startCol, ";"));
            break;
        case '@':
            raw.push_back(makeToken(TokenKind::At, startOff, startLine, startCol, "@"));
            break;
        case ':':
            if (peek() == ':') {
                advance();
                raw.push_back(makeToken(TokenKind::ColonColon, startOff, startLine, startCol, "::"));
            } else {
                raw.push_back(makeToken(TokenKind::Colon, startOff, startLine, startCol, ":"));
            }
            break;
        case '.':
            if (peek() == '.') {
                advance();
                if (peek() == '<') {
                    advance();
                    raw.push_back(makeToken(TokenKind::DotDotLt, startOff, startLine, startCol, "..<"));
                } else {
                    raw.push_back(makeToken(TokenKind::DotDot, startOff, startLine, startCol, ".."));
                }
            } else {
                raw.push_back(makeToken(TokenKind::Dot, startOff, startLine, startCol, "."));
            }
            break;
        case '?':
            if (peek() == '.') {
                advance();
                raw.push_back(makeToken(TokenKind::QuestionDot, startOff, startLine, startCol, "?."));
            } else if (peek() == ':') {
                advance();
                raw.push_back(makeToken(TokenKind::QuestionColon, startOff, startLine, startCol, "?:"));
            } else {
                raw.push_back(makeToken(TokenKind::Question, startOff, startLine, startCol, "?"));
            }
            break;
        case '+':
            if (peek() == '+') {
                advance();
                raw.push_back(makeToken(TokenKind::PlusPlus, startOff, startLine, startCol, "++"));
            } else if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::PlusAssign, startOff, startLine, startCol, "+="));
            } else {
                raw.push_back(makeToken(TokenKind::Plus, startOff, startLine, startCol, "+"));
            }
            break;
        case '-':
            if (peek() == '-') {
                advance();
                raw.push_back(makeToken(TokenKind::MinusMinus, startOff, startLine, startCol, "--"));
            } else if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::MinusAssign, startOff, startLine, startCol, "-="));
            } else if (peek() == '>') {
                advance();
                raw.push_back(makeToken(TokenKind::Arrow, startOff, startLine, startCol, "->"));
            } else {
                raw.push_back(makeToken(TokenKind::Minus, startOff, startLine, startCol, "-"));
            }
            break;
        case '*':
            if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::StarAssign, startOff, startLine, startCol, "*="));
            } else {
                raw.push_back(makeToken(TokenKind::Star, startOff, startLine, startCol, "*"));
            }
            break;
        case '/':
            if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::SlashAssign, startOff, startLine, startCol, "/="));
            } else {
                raw.push_back(makeToken(TokenKind::Slash, startOff, startLine, startCol, "/"));
            }
            break;
        case '%':
            if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::PercentAssign, startOff, startLine, startCol, "%="));
            } else {
                raw.push_back(makeToken(TokenKind::Percent, startOff, startLine, startCol, "%"));
            }
            break;
        case '=':
            if (peek() == '=') {
                advance();
                if (peek() == '=') {
                    advance();
                    raw.push_back(makeToken(TokenKind::EqEqEq, startOff, startLine, startCol, "==="));
                } else {
                    raw.push_back(makeToken(TokenKind::Eq, startOff, startLine, startCol, "=="));
                }
            } else {
                raw.push_back(makeToken(TokenKind::Assign, startOff, startLine, startCol, "="));
            }
            break;
        case '!':
            if (peek() == '=') {
                advance();
                if (peek() == '=') {
                    advance();
                    raw.push_back(makeToken(TokenKind::NeqEqEq, startOff, startLine, startCol, "!=="));
                } else {
                    raw.push_back(makeToken(TokenKind::Neq, startOff, startLine, startCol, "!="));
                }
            } else if (peek() == '!') {
                advance();
                raw.push_back(makeToken(TokenKind::BangBang, startOff, startLine, startCol, "!!"));
            } else {
                raw.push_back(makeToken(TokenKind::Bang, startOff, startLine, startCol, "!"));
            }
            break;
        case '<':
            if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::Le, startOff, startLine, startCol, "<="));
            } else {
                raw.push_back(makeToken(TokenKind::Lt, startOff, startLine, startCol, "<"));
            }
            break;
        case '>':
            if (peek() == '=') {
                advance();
                raw.push_back(makeToken(TokenKind::Ge, startOff, startLine, startCol, ">="));
            } else {
                raw.push_back(makeToken(TokenKind::Gt, startOff, startLine, startCol, ">"));
            }
            break;
        case '&':
            if (peek() == '&') {
                advance();
                raw.push_back(makeToken(TokenKind::AndAnd, startOff, startLine, startCol, "&&"));
            } else {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unexpected character '&' (bitwise and uses 'and')");
            }
            break;
        case '|':
            if (peek() == '|') {
                advance();
                raw.push_back(makeToken(TokenKind::OrOr, startOff, startLine, startCol, "||"));
            } else {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unexpected character '|' (bitwise or uses 'or')");
            }
            break;
        default:
            if (static_cast<unsigned char>(ch) >= 0x80) {
                while (!isAtEnd() && static_cast<unsigned char>(peek()) >= 0x80) {
                    advance();
                }
                m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(m_pos - startOff)}, "non-ASCII characters are only allowed in comments, strings, and character literals");
            } else {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, std::string("unexpected character '") + ch + "'");
            }
            break;
        }
    }

    std::vector<Token> filtered = applyContinuationRules(raw);
    Token eof;
    eof.kind = TokenKind::EndOfFile;
    eof.loc = SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 0};
    filtered.push_back(std::move(eof));
    return filtered;
}

} // namespace yk
