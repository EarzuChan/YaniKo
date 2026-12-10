#include "frontend/lexer.hpp"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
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

int hexVal(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

bool isIdentStart(char ch) {
    return isAsciiAlpha(ch) || ch == '_';
}

bool isIdentContinue(char ch) {
    return isIdentStart(ch) || isAsciiDigit(ch);
}

bool isValidScalar(uint32_t cp) {
    if (cp > 0x10FFFFu) {
        return false;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
        return false;
    }
    return true;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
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
    bool badUnderscore = false;

    if (peek() == '.') {
        isFloat = true;
        advance();
        if (peek() == '_') {
            badUnderscore = true;
        }
        while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
            advance();
        }
    } else if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        base = 16;
        advance();
        advance();
        digitStart = m_pos;
        if (peek() == '_') {
            badUnderscore = true;
        }
        if (!isHexDigit(peek()) && peek() != '_') {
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
        if (peek() == '_') {
            badUnderscore = true;
        }
        if (peek() != '0' && peek() != '1' && peek() != '_') {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "expected binary digits after '0b'");
        }
        while (!isAtEnd() && (peek() == '0' || peek() == '1' || peek() == '_')) {
            advance();
        }
    } else {
        if (peek() == '0' && (isAsciiDigit(peek(1)) || peek(1) == '_')) {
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
            if (m_pos > digitStart && m_source[m_pos - 1] == '_') {
                badUnderscore = true;
            }
            isFloat = true;
            advance();
            while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
                advance();
            }
        }
    }

    if (base == 10 && (peek() == 'e' || peek() == 'E')) {
        if (m_pos > digitStart && m_source[m_pos - 1] == '_') {
            badUnderscore = true;
        }
        isFloat = true;
        advance();
        if (peek() == '+' || peek() == '-') {
            advance();
        }
        if (peek() == '_') {
            badUnderscore = true;
        }
        if (!isAsciiDigit(peek())) {
            m_diag.error(SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 1}, "expected exponent digits in float literal");
        }
        while (!isAtEnd() && (isAsciiDigit(peek()) || peek() == '_')) {
            advance();
        }
    }

    bool isFloat32 = false;
    if (base == 10 && (peek() == 'f' || peek() == 'F')) {
        if (m_pos > digitStart && m_source[m_pos - 1] == '_') {
            badUnderscore = true;
        }
        isFloat = true;
        isFloat32 = true;
        advance();
    }

    if (isFloat) {
        size_t floatEnd = isFloat32 ? (m_pos - 1) : m_pos;
        if (floatEnd > startOff && m_source[floatEnd - 1] == '_') {
            badUnderscore = true;
        }
        if (badUnderscore) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(m_pos - startOff)}, "invalid '_' placement in floating-point literal");
        }

        std::string cleaned;
        cleaned.reserve(floatEnd - startOff);
        for (size_t i = startOff; i < floatEnd; ++i) {
            if (m_source[i] != '_') {
                cleaned.push_back(m_source[i]);
            }
        }

        double val = 0.0;
        bool overflow = false;
        if (!cleaned.empty()) {
            errno = 0;
            char* endPtr = nullptr;
            if (isFloat32) {
                float fv = std::strtof(cleaned.c_str(), &endPtr);
                if (!std::isfinite(fv)) {
                    overflow = true;
                }
                val = static_cast<double>(fv);
            } else {
                double dv = std::strtod(cleaned.c_str(), &endPtr);
                if (!std::isfinite(dv)) {
                    overflow = true;
                }
                val = dv;
            }
        }

        std::string text = m_source.substr(startOff, m_pos - startOff);
        Token tok = makeToken(TokenKind::FloatLit, startOff, startLine, startCol, std::move(text));
        tok.floatValue = val;
        tok.isFloat32 = isFloat32;
        tok.floatOverflow = overflow;
        return tok;
    }

    size_t numEnd = m_pos;
    if (numEnd > digitStart && m_source[numEnd - 1] == '_') {
        badUnderscore = true;
    }
    if (badUnderscore) {
        m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(numEnd - startOff)}, "invalid '_' placement in integer literal");
    }

    uint64_t val = 0;
    bool overflow = false;
    for (size_t i = digitStart; i < numEnd; ++i) {
        char ch = m_source[i];
        if (ch == '_') {
            continue;
        }
        uint64_t digit = static_cast<uint64_t>(hexVal(ch));
        if (val > (std::numeric_limits<uint64_t>::max() - digit) / base) {
            overflow = true;
        } else {
            val = val * base + digit;
        }
    }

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

bool Lexer::decodeEscape(uint32_t& outCp, uint32_t startLine, uint32_t startCol, uint32_t startOff) {
    if (isAtEnd()) {
        m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unterminated escape sequence");
        outCp = 0xFFFDu;
        return false;
    }
    char esc = advance();
    switch (esc) {
    case 't':
        outCp = '\t';
        return true;
    case 'b':
        outCp = '\b';
        return true;
    case 'n':
        outCp = '\n';
        return true;
    case 'r':
        outCp = '\r';
        return true;
    case '\'':
        outCp = '\'';
        return true;
    case '"':
        outCp = '"';
        return true;
    case '\\':
        outCp = '\\';
        return true;
    case '$':
        outCp = '$';
        return true;
    case 'u': {
        if (peek() == '{') {
            advance(); // '{'
            uint32_t cp = 0;
            int digits = 0;
            bool overflow = false;
            while (!isAtEnd() && peek() != '}' && peek() != '\n') {
                int hv = hexVal(peek());
                if (hv < 0) {
                    m_diag.error(SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 1}, "invalid hex digit in unicode escape");
                    advance();
                    continue;
                }
                advance();
                ++digits;
                if (cp > 0x10FFFFu) {
                    overflow = true;
                } else {
                    cp = (cp << 4u) | static_cast<uint32_t>(hv);
                    if (cp > 0x10FFFFu) {
                        overflow = true;
                    }
                }
            }
            if (peek() == '}') {
                advance();
            } else {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "unterminated '\\u{...}' escape");
            }
            if (digits == 0 || overflow || !isValidScalar(cp)) {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "unicode escape out of valid scalar range");
                outCp = 0xFFFDu;
                return false;
            }
            outCp = cp;
            return true;
        }

        uint32_t cp = 0;
        for (int i = 0; i < 4; ++i) {
            int hv = hexVal(peek());
            if (hv < 0) {
                m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, "expected 4 hexadecimal digits in '\\uXXXX' escape");
                outCp = 0xFFFDu;
                return false;
            }
            advance();
            cp = (cp << 4u) | static_cast<uint32_t>(hv);
        }
        if (!isValidScalar(cp)) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 6}, "unicode surrogate is not a valid scalar value");
            outCp = 0xFFFDu;
            return false;
        }
        outCp = cp;
        return true;
    }
    default:
        m_diag.error(SourceLoc{startLine, startCol, startOff, 2}, std::string("unsupported escape sequence '\\") + esc + "'");
        outCp = 0xFFFDu;
        return false;
    }
}

bool Lexer::decodeUtf8Scalar(uint32_t& outCp, uint32_t startLine, uint32_t startCol, uint32_t startOff) {
    uint8_t b0 = static_cast<uint8_t>(advance());
    if (b0 <= 0x7Fu) {
        outCp = b0;
        return true;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (isAtEnd()) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 sequence");
            outCp = 0xFFFDu;
            return false;
        }
        uint8_t b1 = static_cast<uint8_t>(peek());
        if (b1 < 0x80u || b1 > 0xBFu) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 sequence");
            outCp = 0xFFFDu;
            return false;
        }
        advance();
        outCp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6u) | static_cast<uint32_t>(b1 & 0x3Fu);
        return true;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (m_pos + 1 >= m_source.size()) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 sequence");
            outCp = 0xFFFDu;
            return false;
        }
        uint8_t b1 = static_cast<uint8_t>(peek(0));
        uint8_t b2 = static_cast<uint8_t>(peek(1));
        bool b1Ok = (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu) : ((b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
        if (!b1Ok || b2 < 0x80u || b2 > 0xBFu) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 sequence");
            outCp = 0xFFFDu;
            return false;
        }
        advance();
        advance();
        outCp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12u) | (static_cast<uint32_t>(b1 & 0x3Fu) << 6u) | static_cast<uint32_t>(b2 & 0x3Fu);
        return true;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (m_pos + 2 >= m_source.size()) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 sequence");
            outCp = 0xFFFDu;
            return false;
        }
        uint8_t b1 = static_cast<uint8_t>(peek(0));
        uint8_t b2 = static_cast<uint8_t>(peek(1));
        uint8_t b3 = static_cast<uint8_t>(peek(2));
        bool b1Ok = (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu) : ((b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
        if (!b1Ok || b2 < 0x80u || b2 > 0xBFu || b3 < 0x80u || b3 > 0xBFu) {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 sequence");
            outCp = 0xFFFDu;
            return false;
        }
        advance();
        advance();
        advance();
        outCp = (static_cast<uint32_t>(b0 & 0x07u) << 18u) | (static_cast<uint32_t>(b1 & 0x3Fu) << 12u) | (static_cast<uint32_t>(b2 & 0x3Fu) << 6u) | static_cast<uint32_t>(b3 & 0x3Fu);
        return true;
    }

    m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "invalid UTF-8 byte in literal");
    outCp = 0xFFFDu;
    return false;
}

Token Lexer::lexChar() {
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;
    advance(); // '\''

    uint32_t cp = 0;
    int charCount = 0;
    while (!isAtEnd() && peek() != '\'' && peek() != '\n') {
        uint32_t curCp = 0;
        if (peek() == '\\') {
            uint32_t eLine = m_line;
            uint32_t eCol = m_col;
            uint32_t eOff = static_cast<uint32_t>(m_pos);
            advance();
            decodeEscape(curCp, eLine, eCol, eOff);
        } else {
            decodeUtf8Scalar(curCp, m_line, m_col, static_cast<uint32_t>(m_pos));
        }
        if (charCount == 0) {
            cp = curCp;
        }
        ++charCount;
    }

    if (peek() == '\'') {
        advance();
    } else {
        m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unterminated character literal");
    }

    if (charCount == 0) {
        m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(m_pos - startOff)}, "empty character literal");
    } else if (charCount > 1) {
        m_diag.error(SourceLoc{startLine, startCol, startOff, static_cast<uint32_t>(m_pos - startOff)}, "too many characters in character literal");
    }

    Token tok = makeToken(TokenKind::CharLit, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
    tok.charValue = cp;
    return tok;
}

void Lexer::lexStringSegment(std::vector<Token>& out, bool isRaw, bool isFirstSegment) {
    uint32_t startOff = static_cast<uint32_t>(m_pos);
    uint32_t startLine = m_line;
    uint32_t startCol = m_col;
    bool first = isFirstSegment;
    std::string text;

    while (!isAtEnd()) {
        if (isRaw) {
            if (peek() == '"' && peek(1) == '"' && peek(2) == '"') {
                // 超过 3 个连续引号时，多余的前导引号属于内容，最后 3 个闭合
                if (peek(3) == '"') {
                    text.push_back(advance());
                    continue;
                }
                advance();
                advance();
                advance();
                Token tok = makeToken(first ? TokenKind::StringLit : TokenKind::StringEnd, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
                tok.stringValue = std::move(text);
                out.push_back(std::move(tok));
                return;
            }
            if (peek() == '$' && peek(1) == '{') {
                Token part = makeToken(TokenKind::StringPart, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
                part.stringValue = std::move(text);
                out.push_back(std::move(part));

                uint32_t tOff = static_cast<uint32_t>(m_pos);
                uint32_t tLine = m_line;
                uint32_t tCol = m_col;
                advance(); // '$'
                advance(); // '{'
                out.push_back(makeToken(TokenKind::TemplateExprStart, tOff, tLine, tCol, "${"));
                m_stringStack.push_back(StringTemplateCtx{true, 0});
                return;
            }
            if (peek() == '$' && isIdentStart(peek(1))) {
                Token part = makeToken(TokenKind::StringPart, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
                part.stringValue = std::move(text);
                out.push_back(std::move(part));

                uint32_t tOff = static_cast<uint32_t>(m_pos);
                uint32_t tLine = m_line;
                uint32_t tCol = m_col;
                advance(); // '$'
                size_t idStart = m_pos;
                while (!isAtEnd() && isIdentContinue(peek())) {
                    advance();
                }
                std::string id = m_source.substr(idStart, m_pos - idStart);
                out.push_back(makeToken(TokenKind::TemplateIdent, tOff, tLine, tCol, std::move(id)));

                first = false;
                text.clear();
                startOff = static_cast<uint32_t>(m_pos);
                startLine = m_line;
                startCol = m_col;
                continue;
            }
            if (peek() == '\r' && peek(1) == '\n') {
                advance(); // 跳过 '\r'，将 CRLF 统一规范为 '\n'
                text.push_back(advance());
                continue;
            }
            uint32_t cp = 0;
            decodeUtf8Scalar(cp, m_line, m_col, static_cast<uint32_t>(m_pos));
            appendUtf8(text, cp);
            continue;
        }

        // 普通字符串 "..."
        char ch = peek();
        if (ch == '"') {
            advance();
            Token tok = makeToken(first ? TokenKind::StringLit : TokenKind::StringEnd, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
            tok.stringValue = std::move(text);
            out.push_back(std::move(tok));
            return;
        }
        if (ch == '\n' || ch == '\r') {
            m_diag.error(SourceLoc{startLine, startCol, startOff, 1}, "unterminated string literal");
            Token tok = makeToken(first ? TokenKind::StringLit : TokenKind::StringEnd, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
            tok.stringValue = std::move(text);
            out.push_back(std::move(tok));
            return;
        }
        if (ch == '\\') {
            uint32_t eLine = m_line;
            uint32_t eCol = m_col;
            uint32_t eOff = static_cast<uint32_t>(m_pos);
            advance();
            uint32_t cp = 0;
            decodeEscape(cp, eLine, eCol, eOff);
            appendUtf8(text, cp);
            continue;
        }
        if (ch == '$' && peek(1) == '{') {
            Token part = makeToken(TokenKind::StringPart, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
            part.stringValue = std::move(text);
            out.push_back(std::move(part));

            uint32_t tOff = static_cast<uint32_t>(m_pos);
            uint32_t tLine = m_line;
            uint32_t tCol = m_col;
            advance(); // '$'
            advance(); // '{'
            out.push_back(makeToken(TokenKind::TemplateExprStart, tOff, tLine, tCol, "${"));
            m_stringStack.push_back(StringTemplateCtx{false, 0});
            return;
        }
        if (ch == '$' && isIdentStart(peek(1))) {
            Token part = makeToken(TokenKind::StringPart, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
            part.stringValue = std::move(text);
            out.push_back(std::move(part));

            uint32_t tOff = static_cast<uint32_t>(m_pos);
            uint32_t tLine = m_line;
            uint32_t tCol = m_col;
            advance(); // '$'
            size_t idStart = m_pos;
            while (!isAtEnd() && isIdentContinue(peek())) {
                advance();
            }
            std::string id = m_source.substr(idStart, m_pos - idStart);
            out.push_back(makeToken(TokenKind::TemplateIdent, tOff, tLine, tCol, std::move(id)));

            first = false;
            text.clear();
            startOff = static_cast<uint32_t>(m_pos);
            startLine = m_line;
            startCol = m_col;
            continue;
        }

        uint32_t cp = 0;
        decodeUtf8Scalar(cp, m_line, m_col, static_cast<uint32_t>(m_pos));
        appendUtf8(text, cp);
    }

    m_diag.error(SourceLoc{startLine, startCol, startOff, isRaw ? 3u : 1u}, isRaw ? "unterminated raw string literal" : "unterminated string literal");
    Token tok = makeToken(first ? TokenKind::StringLit : TokenKind::StringEnd, startOff, startLine, startCol, m_source.substr(startOff, m_pos - startOff));
    tok.stringValue = std::move(text);
    out.push_back(std::move(tok));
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
    case TokenKind::ColonColon:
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

    // '('、'[' 与 '${' 内部自动忽略换行；'{' 内部语句仍以换行分隔
    std::vector<char> bracketStack;

    for (size_t i = 0; i < raw.size(); ++i) {
        const Token& tok = raw[i];
        if (tok.kind == TokenKind::Newline) {
            if (!bracketStack.empty() && (bracketStack.back() == '(' || bracketStack.back() == '[' || bracketStack.back() == '$')) {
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
        } else if (tok.kind == TokenKind::TemplateExprStart) {
            bracketStack.push_back('$');
        } else if (tok.kind == TokenKind::LBrace) {
            bracketStack.push_back('{');
        } else if (tok.kind == TokenKind::RParen || tok.kind == TokenKind::RBracket || tok.kind == TokenKind::RBrace || tok.kind == TokenKind::TemplateExprEnd) {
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
            if (peek(1) == '"' && peek(2) == '"') {
                advance();
                advance();
                advance();
                lexStringSegment(raw, true, true);
            } else {
                advance();
                lexStringSegment(raw, false, true);
            }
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
            if (!m_stringStack.empty()) {
                ++m_stringStack.back().braceDepth;
            }
            raw.push_back(makeToken(TokenKind::LBrace, startOff, startLine, startCol, "{"));
            break;
        case '}':
            if (!m_stringStack.empty() && m_stringStack.back().braceDepth == 0) {
                bool isRaw = m_stringStack.back().isRaw;
                m_stringStack.pop_back();
                raw.push_back(makeToken(TokenKind::TemplateExprEnd, startOff, startLine, startCol, "}"));
                lexStringSegment(raw, isRaw, false);
            } else {
                if (!m_stringStack.empty()) {
                    --m_stringStack.back().braceDepth;
                }
                raw.push_back(makeToken(TokenKind::RBrace, startOff, startLine, startCol, "}"));
            }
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

    if (!m_stringStack.empty()) {
        m_diag.error(SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 0}, "unterminated string template expression");
    }

    std::vector<Token> filtered = applyContinuationRules(raw);
    Token eof;
    eof.kind = TokenKind::EndOfFile;
    eof.loc = SourceLoc{m_line, m_col, static_cast<uint32_t>(m_pos), 0};
    filtered.push_back(std::move(eof));
    return filtered;
}

} // namespace yk
