#include "syntax/Lexer.h"

#include <array>
#include <format>
#include <utility>

namespace crucio {

namespace {

constexpr auto symbols = std::to_array<std::pair<std::string_view, TokenKind>>({
#define X(name, text) {text, TokenKind::name},
    CRUCIO_SYMBOLS(X)
#undef X
});

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isNameStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool isNamePart(char c) { return isNameStart(c) || isDigit(c); }
bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

int digitValue(char c) {
    if (isDigit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 99;
}

class Lexer {
public:
    Lexer(const SourceFile& file, Diagnostics& diagnostics)
        : text(file.text()), diagnostics(diagnostics) {}

    TokenList run() {
        if (text.starts_with("\xEF\xBB\xBF")) {
            position = 3;
        }
        while (skipSpaceAndComments(), position < text.size()) {
            const uint32_t begin = position;
            isBroken = false;
            const TokenKind kind = next();
            result.tokens.push_back({kind, {begin, position}, isBroken});
        }
        result.tokens.push_back({TokenKind::EndOfFile, {position, position}});
        return std::move(result);
    }

    uint32_t runInText(uint32_t begin, uint32_t end, std::vector<Token>& tokens) {
        text = text.substr(0, end);
        position = begin;
        int depth = 0;
        while (skipSpaceAndComments(), position < text.size()) {
            const uint32_t start = position;
            isBroken = false;
            if (peek() == '\\') {
                ++position;
                error(start, "an expression in a text cannot have quotes or escapes", "put it in a variable first");
                return end;
            }
            const TokenKind kind = next();
            tokens.push_back({kind, {start, position}, isBroken});
            if (depth <= 0 && (kind == TokenKind::RightBrace || kind == TokenKind::Colon)) {
                tokens.push_back({TokenKind::EndOfFile, {position, position}});
                return start;
            }
            if (kind == TokenKind::LeftBrace || kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket) {
                ++depth;
            } else if (kind == TokenKind::RightBrace || kind == TokenKind::RightParen || kind == TokenKind::RightBracket) {
                --depth;
            }
        }
        return end;
    }

private:
    std::string_view text;
    Diagnostics& diagnostics;
    TokenList result;
    uint32_t position = 0;
    bool isBroken = false;

    char peek(uint32_t ahead = 0) const {
        const size_t at = size_t{position} + ahead;
        return at < text.size() ? text[at] : '\0';
    }
    bool atEnd() const { return position >= text.size(); }
    bool startsWith(std::string_view what) const { return text.substr(position).starts_with(what); }

    void error(uint32_t begin, std::string message, std::string hint = {}) {
        diagnostics.error({begin, position}, std::move(message), std::move(hint));
        isBroken = true;
    }

    void skipSpaceAndComments() {
        while (!atEnd()) {
            const uint32_t begin = position;
            if (isSpace(peek())) {
                ++position;
            } else if (startsWith("//")) {
                while (!atEnd() && peek() != '\n') {
                    ++position;
                }
                result.comments.push_back({begin, position});
            } else if (startsWith("/*")) {
                const size_t close = text.find("*/", size_t{position} + 2);
                if (close == std::string_view::npos) {
                    position += 2;
                    error(begin, "this comment is never closed", "add '*/' where it ends");
                    position = static_cast<uint32_t>(text.size());
                } else {
                    position = static_cast<uint32_t>(close + 2);
                }
                result.comments.push_back({begin, position});
            } else {
                return;
            }
        }
    }

    TokenKind next() {
        const char c = peek();
        if (isNameStart(c)) {
            return name();
        }
        if (isDigit(c)) {
            return number();
        }
        if (c == '"') {
            return startsWith("\"\"\"") ? rawString() : string();
        }
        if (c == '\'') {
            return character();
        }
        if (c == '@') {
            return attribute();
        }
        for (const auto& [spelling, kind] : symbols) {
            if (startsWith(spelling)) {
                position += static_cast<uint32_t>(spelling.size());
                return kind;
            }
        }
        const uint32_t begin = position;
        const bool valid = skipCodePoint();
        while (!atEnd() && static_cast<unsigned char>(peek()) >= 0x80) {
            skipCodePoint();
        }
        if (!valid) {
            error(begin, "the file is not valid UTF-8 here", "save it as UTF-8");
        } else {
            error(begin, static_cast<unsigned char>(c) >= 0x80
                             ? "names may use only the letters a to z, digits and '_'"
                             : "this character has no meaning in Crucio");
        }
        return TokenKind::Invalid;
    }

    TokenKind name() {
        const uint32_t begin = position;
        while (isNamePart(peek())) {
            ++position;
        }
        return keywordKind(text.substr(begin, position - begin));
    }

    TokenKind attribute() {
        const uint32_t begin = position++;
        if (peek() < 'a' || peek() > 'z') {
            error(begin, "'@' must be followed by an attribute name");
            return TokenKind::Invalid;
        }
        while (isNamePart(peek())) {
            ++position;
        }
        return TokenKind::Attribute;
    }

    /// Reads digits and '_'. Returns whether there was at least one digit.
    bool digits(int base) {
        bool any = false;
        while (peek() == '_' || digitValue(peek()) < base) {
            any |= peek() != '_';
            ++position;
        }
        return any;
    }

    TokenKind number() {
        const uint32_t begin = position;
        TokenKind kind = TokenKind::Integer;
        const char prefix = peek(1);
        if (peek() == '0' && (prefix == 'x' || prefix == 'b' || prefix == 'o')) {
            position += 2;
            const int base = prefix == 'x' ? 16 : prefix == 'b' ? 2 : 8;
            if (!digits(base)) {
                finishBadNumber(begin, "this number has no digits");
                return kind;
            }
        } else {
            digits(10);
            const bool leadingZero = text[begin] == '0' && position - begin > 1;
            if (peek() == '.' && isDigit(peek(1))) {
                kind = TokenKind::Float;
                ++position;
                digits(10);
            }
            if (peek() == 'e' || peek() == 'E') {
                const uint32_t sign = peek(1) == '+' || peek(1) == '-' ? 1 : 0;
                if (isDigit(peek(1 + sign))) {
                    kind = TokenKind::Float;
                    position += 1 + sign;
                    while (isDigit(peek())) {
                        ++position;
                    }
                }
            }
            if (leadingZero) {
                finishBadNumber(begin, "a number cannot start with 0",
                                "remove the 0, or write 0o for an octal number");
                return kind;
            }
        }
        if (isNamePart(peek())) {
            finishBadNumber(begin, "this is not a valid number");
        }
        return kind;
    }

    void finishBadNumber(uint32_t begin, std::string message, std::string hint = {}) {
        while (isNamePart(peek())) {
            ++position;
        }
        error(begin, std::move(message), std::move(hint));
    }

    /// Skips one code point. Returns false if it is not valid UTF-8.
    bool skipCodePoint() {
        const auto first = static_cast<unsigned char>(peek());
        if (first < 0x80) {
            ++position;
            return true;
        }
        const uint32_t length = first >= 0xC2 && first <= 0xDF   ? 2
                                : first >= 0xE0 && first <= 0xEF ? 3
                                : first >= 0xF0 && first <= 0xF4 ? 4
                                                                 : 0;
        for (uint32_t i = 1; i < length; ++i) {
            const auto byte = static_cast<unsigned char>(peek(i));
            // The second byte rules out overlong forms, surrogates and values
            // past the end of Unicode.
            const unsigned low = i == 1 && first == 0xE0 ? 0xA0 : i == 1 && first == 0xF0 ? 0x90 : 0x80;
            const unsigned high = i == 1 && first == 0xED ? 0x9F : i == 1 && first == 0xF4 ? 0x8F : 0xBF;
            if (byte < low || byte > high) {
                ++position;
                return false;
            }
        }
        position += length == 0 ? 1 : length;
        return length != 0;
    }

    /// Reads one character of a literal, which may be an escape.
    void literalCharacter() {
        const uint32_t begin = position;
        if (peek() != '\\') {
            if (!skipCodePoint()) {
                error(begin, "the file is not valid UTF-8 here", "save it as UTF-8");
            }
            return;
        }
        ++position;
        const char c = peek();
        if (std::string_view("nrt0'\"\\").contains(c) && !atEnd()) {
            ++position;
        } else if (c == 'x') {
            ++position;
            for (int i = 0; i < 2; ++i) {
                if (digitValue(peek()) >= 16) {
                    error(begin, "'\\x' needs two hexadecimal digits");
                    return;
                }
                ++position;
            }
        } else if (c == 'u') {
            ++position;
            codePointEscape(begin);
        } else {
            if (!atEnd() && c != '\n') {
                skipCodePoint();
            }
            error(begin, "unknown escape", "write '\\\\' for a backslash");
        }
    }

    void codePointEscape(uint32_t begin) {
        uint32_t value = 0;
        int count = 0;
        if (peek() == '{') {
            ++position;
            for (; digitValue(peek()) < 16 && count < 7; ++count, ++position) {
                value = value * 16 + static_cast<uint32_t>(digitValue(peek()));
            }
        }
        if (count == 0 || count > 6 || peek() != '}') {
            error(begin, "a code point is written with up to six hexadecimal digits, as in '\\u{1F600}'");
            return;
        }
        ++position;
        if (value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
            error(begin, std::format("U+{:04X} is not a Unicode code point", value));
        }
    }

    TokenKind string() {
        const uint32_t begin = position++;
        while (!atEnd() && peek() != '"' && peek() != '\n') {
            literalCharacter();
        }
        if (peek() == '"') {
            ++position;
        } else {
            error(begin, "this string is never closed", "use \"\"\" for text over several lines");
        }
        return TokenKind::String;
    }

    TokenKind rawString() {
        const uint32_t begin = position;
        const size_t close = text.find("\"\"\"", size_t{position} + 3);
        if (close == std::string_view::npos) {
            position += 3;
            error(begin, "this string is never closed", "add '\"\"\"' where it ends");
            position = static_cast<uint32_t>(text.size());
            return TokenKind::RawString;
        }
        position += 3;
        while (position < close) {
            const uint32_t at = position;
            if (!skipCodePoint()) {
                error(at, "the file is not valid UTF-8 here", "save it as UTF-8");
            }
        }
        position = static_cast<uint32_t>(close + 3);
        return TokenKind::RawString;
    }

    TokenKind character() {
        const uint32_t begin = position++;
        if (peek() == '\'') {
            ++position;
            error(begin, "a character literal cannot be empty");
            return TokenKind::Character;
        }
        int count = 0;
        while (!atEnd() && peek() != '\'' && peek() != '\n') {
            literalCharacter();
            ++count;
        }
        if (peek() != '\'') {
            error(begin, "this character literal is never closed");
            return TokenKind::Character;
        }
        ++position;
        if (count > 1) {
            error(begin, "a character literal holds one character", "use \"...\" for text");
        }
        return TokenKind::Character;
    }
};

} // namespace

TokenList lex(const SourceFile& file, Diagnostics& diagnostics) {
    return Lexer(file, diagnostics).run();
}

uint32_t lexInText(const SourceFile& file, Diagnostics& diagnostics, uint32_t begin, uint32_t end,
                   std::vector<Token>& tokens) {
    return Lexer(file, diagnostics).runInText(begin, end, tokens);
}

} // namespace crucio
