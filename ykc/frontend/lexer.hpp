#pragma once

#include "common/diagnostic.hpp"
#include "frontend/token.hpp"

#include <string>
#include <vector>

namespace yk {

class Lexer {
public:
    Lexer(std::string source, DiagnosticEngine& diag);

    std::vector<Token> tokenize();

private:
    struct StringTemplateCtx {
        bool isRaw = false;
        int braceDepth = 0;
    };

    bool isAtEnd() const;
    char peek(size_t ahead = 0) const;
    char advance();
    void skipSpacesAndComments(bool& sawLineBreak);

    Token lexNumber();
    Token lexIdentifierOrKeyword();
    Token lexChar();
    bool decodeEscape(uint32_t& outCp, uint32_t startLine, uint32_t startCol, uint32_t startOff);
    bool decodeUtf8Scalar(uint32_t& outCp, uint32_t startLine, uint32_t startCol, uint32_t startOff);
    void lexStringSegment(std::vector<Token>& out, bool isRaw, bool isFirstSegment);
    Token makeToken(TokenKind kind, uint32_t startOffset, uint32_t startLine, uint32_t startCol, std::string text);

    static std::vector<Token> applyContinuationRules(const std::vector<Token>& raw);
    static bool continuesAtLineEnd(TokenKind kind);
    static bool continuesAtNextLineStart(TokenKind kind);

    std::string m_source;
    DiagnosticEngine& m_diag;
    size_t m_pos = 0;
    uint32_t m_line = 1;
    uint32_t m_col = 1;
    std::vector<StringTemplateCtx> m_stringStack;
};

} // namespace yk
