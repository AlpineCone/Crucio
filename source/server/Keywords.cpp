#include "server/Keywords.h"

#include <algorithm>
#include <initializer_list>

namespace crucio {

namespace {

constexpr Keyword everyKeyword[] = {
    // Declarations.
    {"import", "import $0;", "use another module"},
    {"import c", "import c \"${1:header.h}\" as ${2:name};", "use a C header"},
    {"pub", {}, "other modules can use it"},
    {"struct", "struct ${1:Name}\n{\n    $0\n}", "a type with fields"},
    {"enum", "enum ${1:Name}\n{\n    $0\n}", "a type with a few possible values"},
    {"union", "union ${1:Name}\n{\n    $0\n}", "fields that share their bytes"},
    {"interface", "interface ${1:Name}\n{\n    $0\n}", "functions that a type must have"},
    {"resource", {}, "must be released exactly once"},
    {"resource struct", "resource struct ${1:Name}\n{\n    $0\n\n    pub void release(self)\n    {\n    }\n}", "must be released exactly once"},
    {"type", "type ${1:Name} = $0;", "another name for a type"},
    {"test", "test \"${1:what it shows}\"\n{\n    $0\n}", "run by 'crucio test'"},
    {"extern", "extern \"C\"\n{\n    $0\n}", "functions from C"},
    {"main", "void main()\n{\n    $0\n}", "where the program starts"},
    {"function", "${1:void} ${2:name}(${3:})\n{\n    $0\n}", "a new function"},
    {"method", "${1:void} ${2:name}(*self)\n{\n    $0\n}", "a function of this type"},
    {"signature", "${1:void} ${2:name}(*self);$0", "a function that a type must have"},
    {"release", "void release(self)\n{\n    $0\n}", "gives back what this holds"},
    // Statements.
    {"if", "if (${1:condition})\n{\n    $0\n}", {}},
    {"else", "else\n{\n    $0\n}", {}},
    {"else if", "else if (${1:condition})\n{\n    $0\n}", {}},
    {"while", "while (${1:condition})\n{\n    $0\n}", {}},
    {"for", "for (${1:item} in ${2:items})\n{\n    $0\n}", "each value of a list"},
    {"for range", "for (${1:i} in 0..${2:count})\n{\n    $0\n}", "each number"},
    {"switch", "switch (${1:value})\n{\n    $0\n}", {}},
    {"return", {}, {}},
    {"fail", {}, "return an error"},
    {"break", "break;$0", {}},
    {"continue", "continue;$0", {}},
    {"defer", {}, "at the end of the block"},
    {"errdefer", {}, "at the end of the block, after an error"},
    {"val", "val ${1:name} = $0;", "a value that stays the same"},
    {"var", "var ${1:name} = $0;", "a variable that can change"},
    {"unsafe", {}, "the compiler cannot check this"},
    {"unsafe block", "unsafe\n{\n    $0\n}", "the compiler cannot check this"},
    {"comptime", {}, "while the program is compiled"},
    {"asm", "asm(\"$0\");", "instructions of the processor"},
    // Values.
    {"if value", "if (${1:condition}) ${2:first} else $0", "one of two values"},
    {"try", {}, "return the error, if there is one"},
    {"catch", "catch (${1:error})\n{\n    $0\n}", "what to do after an error"},
    {"true", {}, {}},
    {"false", {}, {}},
    {"null", {}, "no value"},
};

class Finder {
public:
    Finder(std::string_view text, const std::vector<Token>& all, uint32_t place) : tokens(all) {
        for (count = 0; count < tokens.size() && tokens[count].kind != TokenKind::EndOfFile && tokens[count].range.end <= place; ++count) {
            const TokenKind kind = tokens[count].kind;
            openers.push_back(none);
            // Something that starts at the left side is a new declaration, even if a bracket before it is still open.
            const uint32_t begin = tokens[count].range.begin;
            if ((begin == 0 || text[begin - 1] == '\n') && (isKeyword(kind) || kind == TokenKind::Name)) {
                open.clear();
            }
            if (kind == TokenKind::LeftBrace || kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket) {
                open.push_back(count);
            } else if ((kind == TokenKind::RightBrace || kind == TokenKind::RightParen || kind == TokenKind::RightBracket) && !open.empty()) {
                openers[count] = open.back();
                open.pop_back();
            }
        }
        if (place > 0 && text[place - 1] == '\n') {
            open.clear();
        }
    }

    KeywordsHere find() {
        const size_t outer = open.empty() ? none : open.back();
        const Body body = outer == none ? Body::Top : bodyOf(outer);
        const TokenKind last = before(count);
        if (is(last, {TokenKind::Dot, TokenKind::Val, TokenKind::As, TokenKind::Enum, TokenKind::Union, TokenKind::Interface, TokenKind::Break,
                      TokenKind::Continue}) || (last == TokenKind::Struct && !isValue(before(count - 1)))) {
            result.isNewName = last != TokenKind::Dot;
            return std::move(result);
        }
        if (last == TokenKind::Type || last == TokenKind::Import || last == TokenKind::Test || last == TokenKind::Extern) {
            result.isNewName = last != TokenKind::Import;
            return std::move(result);
        }
        switch (body) {
        case Body::Top:
        case Body::Struct:
        case Body::Enum:
        case Body::Union:
        case Body::Interface: inDeclarations(body); break;
        case Body::Code: inCode(); break;
        case Body::Cases: inCases(); break;
        case Body::Parameters: inParameters(outer); break;
        case Body::Header: inHeader(outer); break;
        case Body::Other: inValue(); break;
        }
        return std::move(result);
    }

private:
    enum class Body { Top, Struct, Enum, Union, Interface, Code, Cases, Parameters, Header, Other };
    static constexpr size_t none = static_cast<size_t>(-1);

    const std::vector<Token>& tokens;
    size_t count = 0; ///< How many tokens are in front of the place.
    std::vector<size_t> openers; ///< For each closing bracket, where it was opened.
    std::vector<size_t> open; ///< The brackets around the place.
    KeywordsHere result;

    static bool is(TokenKind kind, std::initializer_list<TokenKind> kinds) { return std::ranges::find(kinds, kind) != kinds.end(); }

    /// The kind of the token in front of this one.
    TokenKind before(size_t index) const { return index == 0 || index > count ? TokenKind::EndOfFile : tokens[index - 1].kind; }

    void add(std::initializer_list<std::string_view> names) {
        for (const std::string_view name : names) {
            const auto found = std::ranges::find(everyKeyword, name, &Keyword::name);
            if (found != std::end(everyKeyword)) {
                result.keywords.push_back(*found);
            }
        }
    }

    /// Whether a value follows after this token.
    static bool isValue(TokenKind last) {
        return is(last, {TokenKind::Assign, TokenKind::Return, TokenKind::LeftParen, TokenKind::LeftBracket, TokenKind::Comma, TokenKind::Arrow, TokenKind::In,
                         TokenKind::QuestionQuestion, TokenKind::AndAnd, TokenKind::OrOr, TokenKind::EqualEqual, TokenKind::NotEqual, TokenKind::Bang,
                         TokenKind::Less, TokenKind::LessEqual, TokenKind::Greater, TokenKind::GreaterEqual, TokenKind::Plus, TokenKind::Minus,
                         TokenKind::Star, TokenKind::Slash, TokenKind::Percent, TokenKind::Pipe, TokenKind::Caret, TokenKind::Tilde, TokenKind::Fail,
                         TokenKind::PlusAssign, TokenKind::MinusAssign, TokenKind::StarAssign, TokenKind::SlashAssign, TokenKind::Range,
                         TokenKind::RangeInclusive, TokenKind::Else, TokenKind::Comptime, TokenKind::ShiftLeft, TokenKind::Colon});
    }

    /// The kind of the token in front of the brackets that end with this token.
    TokenKind headOf(size_t closing) const {
        return closing < count && openers[closing] != none ? before(openers[closing]) : TokenKind::EndOfFile;
    }

    Body bodyOf(size_t opener) const {
        if (tokens[opener].kind == TokenKind::LeftBracket) {
            return Body::Other;
        }
        if (tokens[opener].kind == TokenKind::LeftParen) {
            const TokenKind head = before(opener);
            if (is(head, {TokenKind::If, TokenKind::While, TokenKind::For, TokenKind::Switch, TokenKind::Catch})) {
                return Body::Header;
            }
            const auto parent = std::ranges::find(open, opener);
            const Body around = parent == open.begin() ? Body::Top : bodyOf(*(parent - 1));
            // A default value of a field can have calls, but those come after a '='.
            for (size_t i = opener; i > 0 && !is(tokens[i - 1].kind, {TokenKind::Semicolon, TokenKind::LeftBrace, TokenKind::RightBrace}); --i) {
                if (tokens[i - 1].kind == TokenKind::Assign) {
                    return Body::Other;
                }
            }
            return is(head, {TokenKind::Name, TokenKind::Greater}) && is(around, {Body::Top, Body::Struct, Body::Enum, Body::Interface}) ? Body::Parameters
                                                                                                                                          : Body::Other;
        }
        // A brace: what it belongs to stands before it.
        const TokenKind last = before(opener);
        if (last == TokenKind::RightParen) {
            const TokenKind head = headOf(opener - 1);
            return head == TokenKind::Switch ? Body::Cases : Body::Code;
        }
        if (last == TokenKind::String && before(opener - 1) == TokenKind::Extern) {
            return Body::Top;
        }
        if (last == TokenKind::Struct) {
            return Body::Struct;
        }
        for (size_t i = opener; i > 0; --i) {
            switch (tokens[i - 1].kind) {
            case TokenKind::Struct: return Body::Struct;
            case TokenKind::Enum: return Body::Enum;
            case TokenKind::Union: return Body::Union;
            case TokenKind::Interface: return Body::Interface;
            case TokenKind::Name:
            case TokenKind::Less:
            case TokenKind::Greater:
            case TokenKind::Colon:
            case TokenKind::Comma:
            case TokenKind::Dot: continue;
            default: break;
            }
            break;
        }
        return is(last, {TokenKind::Name, TokenKind::Greater}) ? Body::Other : Body::Code; // Fields of a value, or a block.
    }

    static bool is(Body body, std::initializer_list<Body> bodies) { return std::ranges::find(bodies, body) != bodies.end(); }

    void inDeclarations(Body body) {
        bool isPublic = false, isUnsafe = false, isResource = false, isComptime = false;
        size_t i = count;
        for (; i > 0; --i) {
            const TokenKind kind = tokens[i - 1].kind;
            if (kind == TokenKind::Pub) {
                isPublic = true;
            } else if (kind == TokenKind::Unsafe) {
                isUnsafe = true;
            } else if (kind == TokenKind::Resource) {
                isResource = true;
            } else if (kind == TokenKind::Comptime) {
                isComptime = true;
            } else if (kind == TokenKind::RightParen && openers[i - 1] != none && before(openers[i - 1]) == TokenKind::Attribute) {
                i = openers[i - 1]; // An attribute with values.
            } else if (kind != TokenKind::Attribute) {
                break;
            }
        }
        const TokenKind start = before(i);
        const bool isStart = is(start, {TokenKind::EndOfFile, TokenKind::Semicolon, TokenKind::LeftBrace, TokenKind::RightBrace});
        if (body == Body::Enum && !isPublic && !isUnsafe && is(start, {TokenKind::Comma, TokenKind::LeftBrace})) {
            result.isNewName = true; // Another variant, though a method can follow too.
            if (start == TokenKind::Comma) {
                add({"pub"});
            }
            return;
        }
        if (!isStart && !(body == Body::Enum && start == TokenKind::Comma)) {
            bool isAssigned = false;
            for (size_t k = i; k > 0 && !is(tokens[k - 1].kind, {TokenKind::Semicolon, TokenKind::LeftBrace, TokenKind::RightBrace}); --k) {
                isAssigned = isAssigned || tokens[k - 1].kind == TokenKind::Assign;
            }
            if (isAssigned) {
                inValue();
            } else if (is(start, {TokenKind::Name, TokenKind::Greater})) {
                result.isNewName = true;
            } else {
                result.wantsTypes = start == TokenKind::Var || start == TokenKind::Star;
                if (start == TokenKind::Star || start == TokenKind::RightBracket) {
                    result.keywords.push_back({"var", {}, "can change what it points to"});
                }
            }
            return;
        }
        if (isResource) {
            add({"struct", "enum"});
            return;
        }
        if (isComptime) {
            return;
        }
        result.startsLine = result.wantsTypes = true;
        if (isUnsafe) {
            return;
        }
        result.prefersKeywords = body == Body::Top || !isPublic;
        if (body == Body::Top) {
            add({"struct", "enum", "interface", "union", "resource struct", "resource", "type", "import", "import c", "function", "val", "var", "unsafe", "extern"});
            if (!isPublic) {
                add({"pub", "test", "main", "comptime"});
            }
            return;
        }
        if (!isPublic && body != Body::Interface) {
            add({"pub"});
        }
        if (body == Body::Interface) {
            add({"signature", "unsafe"});
        } else if (body != Body::Union) {
            add({"method", "unsafe"});
            if (isInResource()) {
                add({"release"});
            }
        }
    }

    bool isInResource() const {
        size_t i = open.back();
        while (i > 0 && !is(tokens[i].kind, {TokenKind::Struct, TokenKind::Enum, TokenKind::Semicolon, TokenKind::RightBrace})) {
            --i;
        }
        return before(i) == TokenKind::Resource;
    }

    void inParameters(size_t opener) {
        const TokenKind last = before(count);
        const size_t parent = open.size() > 1 ? open[open.size() - 2] : none;
        const bool isMethod = parent != none && is(bodyOf(parent), {Body::Struct, Body::Enum, Body::Interface});
        const bool isFirst = last == TokenKind::LeftParen;
        if (isFirst && isMethod) {
            result.keywords.push_back({"*self", {}, "only reads the value"});
            result.keywords.push_back({"*var self", {}, "can change the value"});
            result.keywords.push_back({"self", {}, "takes the value"});
        }
        if (last == TokenKind::Star) {
            result.keywords.push_back({"var", {}, "can change what it points to"});
        }
        if (isMethod && is(last, {TokenKind::Star, TokenKind::Var}) && (before(count - 1) == TokenKind::LeftParen || before(count - 2) == TokenKind::LeftParen)) {
            result.keywords.push_back({"self", {}, "the value itself"});
        }
        if (is(last, {TokenKind::Name, TokenKind::Greater}) && opener + 1 < count) {
            result.isNewName = true;
        } else if (last == TokenKind::Assign) {
            inValue();
        } else {
            result.wantsTypes = true;
        }
    }

    /// Inside of the parentheses after 'if', 'while', 'for', 'switch' and 'catch'.
    void inHeader(size_t opener) {
        const TokenKind head = before(opener);
        if (head == TokenKind::Catch) {
            result.isNewName = true;
            return;
        }
        if (head == TokenKind::For) {
            const auto start = tokens.begin() + static_cast<std::ptrdiff_t>(opener);
            const auto end = tokens.begin() + static_cast<std::ptrdiff_t>(count);
            if (std::ranges::none_of(start, end, [](const Token& token) { return token.kind == TokenKind::In; })) {
                result.isNewName = true;
                if (before(count) == TokenKind::Name) {
                    result.keywords.push_back({"in", {}, {}});
                } else if (before(count) == TokenKind::Star) {
                    result.keywords.push_back({"var", {}, "can change the values"});
                }
                return;
            }
        }
        inValue();
    }

    void inCode() {
        const TokenKind last = before(count);
        const bool isAfterBlock = last == TokenKind::RightBrace;
        if (is(last, {TokenKind::Semicolon, TokenKind::LeftBrace, TokenKind::RightBrace})) {
            startStatement();
            if (isAfterBlock && openers[count - 1] != none) {
                const size_t brace = openers[count - 1];
                const bool isIf = before(brace) == TokenKind::RightParen && headOf(brace - 1) == TokenKind::If;
                if (isIf) {
                    add({"else", "else if"});
                }
            }
            return;
        }
        if (last == TokenKind::Else && before(count - 1) == TokenKind::RightBrace) {
            add({"if"});
            return;
        }
        if (last == TokenKind::Comptime) {
            const TokenKind start = before(count - 1);
            if (is(start, {TokenKind::Semicolon, TokenKind::LeftBrace, TokenKind::RightBrace})) {
                add({"if", "for", "for range", "while", "val", "var"});
                result.wantsTypes = true;
                return;
            }
        }
        if (last == TokenKind::Var) {
            result.wantsTypes = true;
            if (before(count - 1) == TokenKind::Star || before(count - 1) == TokenKind::Amp) {
                result.wantsTypes = before(count - 1) == TokenKind::Star;
            }
            return;
        }
        if (is(last, {TokenKind::Defer, TokenKind::ErrDefer})) {
            add({"unsafe"});
            return;
        }
        if (last == TokenKind::Unsafe) {
            add({"asm"});
            return;
        }
        inValue();
    }

    void startStatement() {
        result.startsLine = result.wantsTypes = true;
        add({"if", "for", "for range", "while", "switch", "return", "val", "var", "try", "defer", "errdefer", "fail", "unsafe", "unsafe block", "comptime", "asm"});
        for (const size_t brace : open) {
            if (tokens[brace].kind == TokenKind::LeftBrace && before(brace) == TokenKind::RightParen && is(headOf(brace - 1), {TokenKind::While, TokenKind::For})) {
                add({"break", "continue"});
                break;
            }
        }
    }

    void inCases() {
        const TokenKind last = before(count);
        if (is(last, {TokenKind::LeftBrace, TokenKind::Comma, TokenKind::RightBrace})) {
            result.isPattern = true;
            result.keywords.push_back({"else", "else => $0", "every other value"});
            return;
        }
        inValue();
        if (last == TokenKind::Arrow) {
            add({"return", "fail", "break", "continue"});
        }
    }

    void inValue() {
        const TokenKind last = before(count);
        if (last == TokenKind::Amp) {
            result.keywords.push_back({"var", {}, "a pointer that can change it"});
            return;
        }
        if (last == TokenKind::Try) {
            add({"unsafe"});
            return;
        }
        if (last == TokenKind::RightParen && is(headOf(count - 1), {TokenKind::If, TokenKind::Catch})) {
            addValues();
            return;
        }
        if (last == TokenKind::Less && count > 1 && tokens[count - 1].range.begin == tokens[count - 2].range.end) {
            result.wantsTypes = true; // As in 'List<'.
            return;
        }
        if (isValue(last)) {
            addValues();
            if (last == TokenKind::QuestionQuestion) {
                add({"return", "fail", "break", "continue"});
            }
            return;
        }
        if (is(last, {TokenKind::Name, TokenKind::RightParen, TokenKind::RightBracket, TokenKind::RightBrace, TokenKind::Integer, TokenKind::Float,
                      TokenKind::String, TokenKind::Character, TokenKind::True, TokenKind::False, TokenKind::Null})) {
            // After a value: its error, or the other branch.
            result.isNewName = true;
            if (last == TokenKind::RightParen) {
                add({"catch"});
            }
            size_t branches = 0;
            for (size_t i = count; i > 0 && !is(tokens[i - 1].kind, {TokenKind::Semicolon, TokenKind::LeftBrace}); --i) {
                if (tokens[i - 1].kind == TokenKind::Else) {
                    break;
                }
                branches += tokens[i - 1].kind == TokenKind::If ? 1 : 0;
            }
            if (branches > 0) {
                result.keywords.push_back({"else", {}, "the other value"});
            }
        }
    }

    void addValues() {
        add({"if value", "switch", "true", "false", "null", "try", "unsafe", "comptime"});
        const auto value = std::ranges::find(result.keywords, std::string_view("if value"), &Keyword::name);
        value->name = "if";
    }
};

} // namespace

KeywordsHere keywordsAt(std::string_view text, const TokenList& tokens, uint32_t place) { return Finder(text, tokens.tokens, place).find(); }

} // namespace crucio
