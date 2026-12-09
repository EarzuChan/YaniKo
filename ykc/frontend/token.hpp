#pragma once

#include "common/diagnostic.hpp"

#include <cstdint>
#include <string>

namespace yk {

enum class TokenKind : uint16_t {
    EndOfFile = 0,
    Newline,

    Identifier,
    IntLit,
    FloatLit,
    CharLit,
    StringLit,
    StringPart,
    StringEnd,
    TemplateIdent,
    TemplateExprStart,
    TemplateExprEnd,

    // 硬关键字（LANG 2.2）
    KwFun,
    KwVal,
    KwVar,
    KwConst,
    KwStruct,
    KwClass,
    KwEnum,
    KwInterface,
    KwObject,
    KwCompanion,
    KwTypealias,
    KwNamespace,
    KwImport,
    KwIf,
    KwElse,
    KwWhen,
    KwFor,
    KwIn,
    KwWhile,
    KwBreak,
    KwContinue,
    KwReturn,
    KwDefer,
    KwIs,
    KwAs,
    KwNull,
    KwTrue,
    KwFalse,
    KwThis,

    // 保留关键字（不可作标识符）
    KwTry,
    KwCatch,
    KwThrow,
    KwFinally,
    KwSuper,
    KwOpen,
    KwAbstract,
    KwReified,
    KwSuspend,
    KwYield,
    KwAsync,
    KwAwait,
    KwProtected,
    KwNew,
    KwUnsafe,

    // 分隔符与括号
    LParen,
    RParen,
    LBracket,
    RBracket,
    LBrace,
    RBrace,
    Comma,
    Colon,
    Semicolon,
    Dot,
    DotDot,
    DotDotLt,
    Question,
    QuestionDot,
    QuestionColon,
    BangBang,
    Arrow,
    At,
    ColonColon,

    // 运算符
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    PlusPlus,
    MinusMinus,
    Assign,
    PlusAssign,
    MinusAssign,
    StarAssign,
    SlashAssign,
    PercentAssign,
    Eq,
    Neq,
    EqEqEq,
    NeqEqEq,
    Lt,
    Le,
    Gt,
    Ge,
    AndAnd,
    OrOr,
    Bang
};

enum class IntSuffix : uint8_t {
    None = 0,
    Long,
    Unsigned,
    UnsignedLong
};

struct Token {
    TokenKind kind = TokenKind::EndOfFile;
    SourceLoc loc;
    std::string text;
    uint64_t intValue = 0;
    IntSuffix intSuffix = IntSuffix::None;
    bool intOverflow = false;
    double floatValue = 0.0;
    bool isFloat32 = false;
    bool floatOverflow = false;
    uint32_t charValue = 0;
    std::string stringValue;
};

inline bool isReservedKeyword(TokenKind kind) {
    switch (kind) {
    case TokenKind::KwTry:
    case TokenKind::KwCatch:
    case TokenKind::KwThrow:
    case TokenKind::KwFinally:
    case TokenKind::KwSuper:
    case TokenKind::KwOpen:
    case TokenKind::KwAbstract:
    case TokenKind::KwReified:
    case TokenKind::KwSuspend:
    case TokenKind::KwYield:
    case TokenKind::KwAsync:
    case TokenKind::KwAwait:
    case TokenKind::KwProtected:
    case TokenKind::KwNew:
    case TokenKind::KwUnsafe:
        return true;
    default:
        return false;
    }
}

} // namespace yk
