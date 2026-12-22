#pragma once

#include "text/SourceFile.h"

#include <cstdint>
#include <string_view>
#include <vector>

namespace crucio {

// Every keyword of the language, with the enum value that stands for it.
#define CRUCIO_KEYWORDS(X)                                                                         \
    X(As, "as") X(Asm, "asm") X(Break, "break") X(Capturing, "capturing") X(Catch, "catch")        \
    X(Comptime, "comptime") X(Continue, "continue") X(Defer, "defer") X(Else, "else") X(Enum, "enum") \
    X(ErrDefer, "errdefer") X(Extern, "extern") X(Fail, "fail") X(False, "false") X(For, "for")    \
    X(If, "if") X(Import, "import") X(In, "in") X(Interface, "interface") X(Null, "null")          \
    X(Pub, "pub") X(Resource, "resource") X(Return, "return") X(Self, "self")                      \
    X(Struct, "struct") X(Switch, "switch") X(Test, "test") X(True, "true") X(Try, "try")          \
    X(Type, "type") X(Union, "union") X(Unsafe, "unsafe") X(Val, "val") X(Var, "var")              \
    X(While, "while")

// Every token with a fixed spelling. Longer spellings come before their
// prefixes, because the lexer takes the first match. `>>` and `>>=` are absent:
// the parser joins them, so that List<List<int32>> closes twice.
#define CRUCIO_SYMBOLS(X)                                                                          \
    X(Ellipsis, "...") X(RangeInclusive, "..=") X(ShiftLeftAssign, "<<=")                          \
    X(WrapPlusAssign, "+%=") X(WrapMinusAssign, "-%=") X(WrapStarAssign, "*%=")                    \
    X(Range, "..") X(Arrow, "=>") X(EqualEqual, "==") X(NotEqual, "!=") X(LessEqual, "<=")         \
    X(GreaterEqual, ">=") X(ShiftLeft, "<<") X(AndAnd, "&&") X(OrOr, "||")                         \
    X(QuestionQuestion, "??") X(PlusAssign, "+=") X(MinusAssign, "-=") X(StarAssign, "*=")         \
    X(SlashAssign, "/=") X(PercentAssign, "%=") X(AmpAssign, "&=") X(PipeAssign, "|=")             \
    X(CaretAssign, "^=") X(WrapPlus, "+%") X(WrapMinus, "-%") X(WrapStar, "*%")                    \
    X(LeftParen, "(") X(RightParen, ")") X(LeftBracket, "[") X(RightBracket, "]")                  \
    X(LeftBrace, "{") X(RightBrace, "}") X(Comma, ",") X(Semicolon, ";") X(Colon, ":")             \
    X(Dot, ".") X(Assign, "=") X(Less, "<") X(Greater, ">") X(Plus, "+") X(Minus, "-")             \
    X(Star, "*") X(Slash, "/") X(Percent, "%") X(Amp, "&") X(Pipe, "|") X(Caret, "^")              \
    X(Tilde, "~") X(Bang, "!") X(Question, "?")

enum class TokenKind : uint8_t {
    EndOfFile,
    Invalid,
    Name,
    Attribute,
    Integer,
    Float,
    Character,
    String,
    RawString,
#define X(name, text) name,
    CRUCIO_KEYWORDS(X)
    CRUCIO_SYMBOLS(X)
#undef X
};

struct Token {
    TokenKind kind = TokenKind::EndOfFile;
    SourceRange range;
    /// The lexer has reported an error in this token.
    bool isBroken = false;
};

/// How the token is named in messages: its spelling in quotes, or what it is.
std::string_view describe(TokenKind kind);

/// The kind of a keyword, or Name.
TokenKind keywordKind(std::string_view text);

bool isKeyword(TokenKind kind);

} // namespace crucio
