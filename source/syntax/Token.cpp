#include "syntax/Token.h"

#include <algorithm>
#include <array>
#include <utility>

namespace crucio {

namespace {

constexpr auto keywords = std::to_array<std::pair<std::string_view, TokenKind>>({
#define X(name, text) {text, TokenKind::name},
    CRUCIO_KEYWORDS(X)
#undef X
});
static_assert(std::ranges::is_sorted(keywords, {}, &std::pair<std::string_view, TokenKind>::first));

} // namespace

std::string_view describe(TokenKind kind) {
    switch (kind) {
    case TokenKind::EndOfFile: return "the end of the file";
    case TokenKind::Invalid: return "an invalid character";
    case TokenKind::Name: return "a name";
    case TokenKind::Attribute: return "an attribute";
    case TokenKind::Integer:
    case TokenKind::Float: return "a number";
    case TokenKind::Character: return "a character";
    case TokenKind::String:
    case TokenKind::RawString: return "a string";
#define X(name, text) case TokenKind::name: return "'" text "'";
    CRUCIO_KEYWORDS(X)
    CRUCIO_SYMBOLS(X)
#undef X
    }
    std::unreachable();
}

TokenKind keywordKind(std::string_view text) {
    const auto found = std::ranges::lower_bound(keywords, text, {},
                                                &std::pair<std::string_view, TokenKind>::first);
    return found != keywords.end() && found->first == text ? found->second : TokenKind::Name;
}

bool isKeyword(TokenKind kind) {
    return kind >= TokenKind::As && kind <= TokenKind::While;
}

} // namespace crucio
