#include "syntax/Parser.h"

#include <format>
#include <optional>
#include <utility>

namespace crucio {

namespace {

constexpr uint32_t none = UINT32_MAX;

class Parser {
public:
    Parser(const SourceFile& file, Diagnostics& diagnostics, SyntaxTree& tree, uint32_t first = 0)
        : file(file), diagnostics(diagnostics), arena(tree.arena), tokens(tree.source.tokens), firstIndex(first),
          position(first) {
        matchBrackets();
    }

    List<Node*> parseFile() {
        std::vector<Node*> items;
        while (!at(TokenKind::EndOfFile)) {
            const uint32_t start = position;
            items.push_back(finishItem(parseItem(true)));
            recover(start);
        }
        return arena.copy(items);
    }

    Node* parseInText() {
        Node* expr = parseExpr();
        if (!at(TokenKind::Colon) && !at(TokenKind::RightBrace)) {
            errorExpected("'}'");
        }
        return finishItem(expr);
    }

    List<Node*> parseStatements() {
        std::vector<Node*> statements;
        while (!at(TokenKind::EndOfFile)) {
            const uint32_t start = position;
            statements.push_back(finishItem(parseStatement()));
            recover(start);
        }
        return arena.copy(statements);
    }

private:
    const SourceFile& file;
    Diagnostics& diagnostics;
    Arena& arena;
    const std::vector<Token>& tokens;
    /// For every opening bracket, the index of the one that closes it, or none.
    /// It has no entries for the tokens before `firstIndex`.
    std::vector<uint32_t> closing;
    const uint32_t firstIndex;
    uint32_t position;
    uint32_t depth = 0;
    /// Set by an error and cleared once parsing is back on solid ground. While
    /// it is set, further errors are consequences of the first and stay quiet.
    bool panicking = false;

    // Limits that keep hostile or generated input from exhausting the stack,
    // here and in every later pass that walks the tree. Depth counts nested
    // calls of the parser. Height also counts what loops build, such as
    // a + b + c, which is a tall tree although no call is nested.
    static constexpr uint32_t maxDepth = 512;
    static constexpr uint32_t maxHeight = 2000;

    struct Finished {
        uint32_t firstToken;
        uint32_t height;
    };
    /// The nodes that are complete but not yet part of a larger one.
    std::vector<Finished> finished;
    /// The declaration or statement being parsed is too tall to keep.
    bool isTooTall = false;

    // ------------------------------------------------------------ tokens

    TokenKind kind(uint32_t index) const {
        return index < tokens.size() ? tokens[index].kind : TokenKind::EndOfFile;
    }
    TokenKind current() const { return tokens[position].kind; }
    TokenKind peek(uint32_t ahead = 1) const { return kind(position + ahead); }
    bool at(TokenKind wanted) const { return current() == wanted; }
    std::string_view text(uint32_t index) const { return file.text(tokens[index].range); }
    /// Whether nothing stands between a token and the one after it.
    bool adjacent(uint32_t index) const {
        return index + 1 < tokens.size() && tokens[index].range.end == tokens[index + 1].range.begin;
    }

    void advance() {
        if (!at(TokenKind::EndOfFile)) {
            ++position;
        }
    }
    bool accept(TokenKind wanted) {
        if (!at(wanted)) {
            return false;
        }
        advance();
        return true;
    }

    void error(SourceRange range, std::string message, std::string hint = {}) {
        // The lexer has already explained a broken token.
        const bool explained = tokens[position].isBroken || (position > 0 && tokens[position - 1].isBroken);
        if (!panicking && !explained) {
            diagnostics.error(range, std::move(message), std::move(hint));
        }
        panicking = true;
    }
    void errorHere(std::string message, std::string hint = {}) {
        error(tokens[position].range, std::move(message), std::move(hint));
    }
    void errorExpected(std::string_view what, std::string hint = {}) {
        errorHere(std::format("expected {}, found {}", what, describeCurrent()), std::move(hint));
    }
    std::string describeCurrent() const {
        if (at(TokenKind::Name)) {
            return std::format("'{}'", text(position));
        }
        return std::string(describe(current()));
    }

    bool expect(TokenKind wanted, std::string hint = {}) {
        if (accept(wanted)) {
            return true;
        }
        if (wanted == TokenKind::Semicolon && position > 0) {
            // Point at the end of the code that lacks it, not at the next line.
            const uint32_t end = tokens[position - 1].range.end;
            error({end, end}, std::format("expected ';', found {}", describeCurrent()), std::move(hint));
        } else {
            errorExpected(describe(wanted), std::move(hint));
        }
        return false;
    }

    Name parseName(std::string_view what) {
        if (at(TokenKind::Name)) {
            return takeName();
        }
        if (isKeyword(current())) {
            errorHere(std::format("{} is a keyword and cannot be {}", describe(current()), what));
            // Read on as if it were a name, unless it starts the next thing.
            if (peek() == TokenKind::Assign || peek() == TokenKind::LeftParen) {
                return takeName();
            }
        } else {
            errorExpected(what);
        }
        return {};
    }
    /// A name in a place where keywords are ordinary names.
    Name parseWord(std::string_view what) {
        return isKeyword(current()) ? takeName() : parseName(what);
    }
    Name takeName() {
        const Name name{text(position), position};
        advance();
        return name;
    }

    void matchBrackets() {
        closing.assign(tokens.size() - firstIndex, none);
        std::vector<uint32_t> open;
        for (uint32_t i = firstIndex; i < tokens.size(); ++i) {
            switch (tokens[i].kind) {
            case TokenKind::LeftParen:
            case TokenKind::LeftBracket:
            case TokenKind::LeftBrace: open.push_back(i); break;
            case TokenKind::RightParen: close(open, TokenKind::LeftParen, i); break;
            case TokenKind::RightBracket: close(open, TokenKind::LeftBracket, i); break;
            case TokenKind::RightBrace: close(open, TokenKind::LeftBrace, i); break;
            default: break;
            }
        }
    }
    void close(std::vector<uint32_t>& open, TokenKind opener, uint32_t index) {
        // A brace outranks the others, so that one missing ')' does not spoil
        // the rest of the file.
        while (!open.empty() && tokens[open.back()].kind != opener) {
            if (opener != TokenKind::LeftBrace) {
                return;
            }
            open.pop_back();
        }
        if (!open.empty()) {
            closing[open.back() - firstIndex] = index;
            open.pop_back();
        }
    }

    uint32_t closingOf(uint32_t index) const { return closing[index - firstIndex]; }

    /// After an error, skips to the end of the statement or declaration that
    /// began at `start`. Always moves forward.
    void recover(uint32_t start) {
        if (panicking) {
            while (!at(TokenKind::EndOfFile) && !at(TokenKind::RightBrace)) {
                if (at(TokenKind::Semicolon)) {
                    advance();
                    break;
                }
                if (position > start && startsStatement(current())) {
                    break;
                }
                const bool wasBrace = at(TokenKind::LeftBrace);
                position = closingOf(position) != none ? closingOf(position) + 1 : position + 1;
                if (wasBrace && !at(TokenKind::Semicolon) && !at(TokenKind::Else)) {
                    break;
                }
            }
            panicking = false;
        }
        if (position == start) {
            errorHere(std::format("unexpected {}", describeCurrent()));
            panicking = false;
            advance();
        }
    }
    static bool startsStatement(TokenKind kind) {
        switch (kind) {
        case TokenKind::Break:
        case TokenKind::Continue:
        case TokenKind::Defer:
        case TokenKind::Enum:
        case TokenKind::ErrDefer:
        case TokenKind::Fail:
        case TokenKind::For:
        case TokenKind::Import:
        case TokenKind::Interface:
        case TokenKind::Pub:
        case TokenKind::Resource:
        case TokenKind::Return:
        case TokenKind::Test:
        case TokenKind::Union:
        case TokenKind::Val:
        case TokenKind::While: return true;
        default: return false;
        }
    }

    // ------------------------------------------------------------ nodes

    template <typename T>
    T* finish(T* node, uint32_t first) {
        node->firstToken = first;
        node->endToken = std::max(position, first);
        // Everything that starts at or after this node is inside it.
        uint32_t height = 0;
        while (!finished.empty() && finished.back().firstToken >= first) {
            height = std::max(height, finished.back().height);
            finished.pop_back();
        }
        finished.push_back({first, height + 1});
        if (height + 1 > maxHeight && !isTooTall) {
            errorHere("this code is too long or nested too deeply", "split it into smaller parts");
            isTooTall = true;
        }
        return node;
    }
    /// Ends an item of the file. One that is too tall is left out of the tree.
    Node* finishItem(Node* item) {
        finished.clear();
        return std::exchange(isTooTall, false) ? errorNode() : item;
    }
    template <typename T>
    T* make() {
        return arena.create<T>();
    }
    Node* errorNode() { return finish(make<ErrorNode>(), position); }

    class DepthGuard {
    public:
        explicit DepthGuard(uint32_t& depth) : depth(depth) { ++depth; }
        ~DepthGuard() { --depth; }
        DepthGuard(const DepthGuard&) = delete;
        DepthGuard& operator=(const DepthGuard&) = delete;

    private:
        uint32_t& depth;
    };
    bool tooDeep() {
        if (depth <= maxDepth) {
            return false;
        }
        errorHere("this code is nested too deeply", "move part of it into a function or a variable");
        return true;
    }

    // ------------------------------------------------------------ scanning
    //
    // Types and expressions share many tokens. These functions look ahead
    // without building anything. Each returns the index after what it
    // recognized, or none.

    uint32_t scanPath(uint32_t index) const {
        if (kind(index) != TokenKind::Name) {
            return none;
        }
        ++index;
        while (kind(index) == TokenKind::Dot && kind(index + 1) == TokenKind::Name) {
            index += 2;
        }
        return index;
    }

    uint32_t scanNamed(uint32_t index, uint32_t level = 0) const {
        index = scanPath(index);
        if (index != none && kind(index) == TokenKind::Less) {
            const uint32_t end = scanGenericArguments(index, level + 1);
            return end != none ? end : index;
        }
        return index;
    }

    uint32_t scanGenericArguments(uint32_t index, uint32_t level = 0) const {
        do {
            ++index;
            switch (kind(index)) {
            case TokenKind::Integer:
            case TokenKind::Character:
            case TokenKind::True:
            case TokenKind::False: ++index; break;
            default: index = scanType(index, level + 1);
            }
            if (index == none) {
                return none;
            }
        } while (kind(index) == TokenKind::Comma);
        return kind(index) == TokenKind::Greater ? index + 1 : none;
    }

    uint32_t scanPrefixType(uint32_t index, uint32_t level = 0) const {
        while (true) {
            switch (kind(index)) {
            case TokenKind::Star:
                ++index;
                if (kind(index) == TokenKind::Var) {
                    ++index;
                }
                continue;
            case TokenKind::Question:
            case TokenKind::QuestionQuestion:
            case TokenKind::Bang: ++index; continue;
            case TokenKind::LeftBracket:
                if (closingOf(index) == none) {
                    return none;
                }
                if (closingOf(index) == index + 1 && kind(index + 2) == TokenKind::Var) {
                    ++index;
                }
                index = kind(index) == TokenKind::LeftBracket ? closingOf(index) + 1 : index + 2;
                continue;
            case TokenKind::LeftParen: {
                if (level > maxDepth) {
                    return none;
                }
                const uint32_t end = scanType(index + 1, level + 1);
                return end != none && kind(end) == TokenKind::RightParen ? end + 1 : none;
            }
            case TokenKind::Name: {
                if (level > maxDepth) {
                    return none;
                }
                index = scanNamed(index, level);
                if (kind(index) == TokenKind::Bang) {
                    ++index;
                    continue;
                }
                return index;
            }
            default: return none;
            }
        }
    }

    uint32_t scanType(uint32_t index, uint32_t level = 0) const {
        if (kind(index) == TokenKind::Capturing) {
            ++index;
        }
        index = scanPrefixType(index, level);
        while (index != none && kind(index) == TokenKind::LeftParen) {
            const uint32_t end = scanFunctionParameters(index, level);
            if (end == none) {
                break;
            }
            index = end;
        }
        return index;
    }

    uint32_t scanFunctionParameters(uint32_t index, uint32_t level) const {
        if (kind(index + 1) == TokenKind::RightParen) {
            return index + 2;
        }
        do {
            index = scanType(index + 1, level + 1);
        } while (index != none && kind(index) == TokenKind::Comma);
        return index != none && kind(index) == TokenKind::RightParen ? index + 1 : none;
    }

    /// Whether a type followed by a name starts here.
    bool atDeclaration() const {
        const uint32_t end = scanType(position);
        return end != none && kind(end) == TokenKind::Name;
    }

    /// If `type(parameters) {` starts here, the index of its '('.
    uint32_t scanInlineFunction() const {
        uint32_t index = scanPrefixType(at(TokenKind::Capturing) ? position + 1 : position);
        while (index != none && kind(index) == TokenKind::LeftParen && closingOf(index) != none) {
            const TokenKind after = kind(closingOf(index) + 1);
            if (after == TokenKind::LeftBrace) {
                return index;
            }
            if (after != TokenKind::LeftParen) {
                return none;
            }
            index = scanFunctionParameters(index, 0);
        }
        return none;
    }

    /// Whether the '<' here opens generic arguments and not a comparison.
    bool atGenericArguments() const {
        if (!at(TokenKind::Less)) {
            return false;
        }
        const uint32_t end = scanGenericArguments(position);
        if (end == none) {
            return false;
        }
        switch (kind(end)) {
        case TokenKind::LeftParen:
        case TokenKind::RightParen:
        case TokenKind::Dot:
        case TokenKind::Comma:
        case TokenKind::Semicolon:
        case TokenKind::RightBracket:
        case TokenKind::RightBrace: return true;
        default: return false;
        }
    }

    // ------------------------------------------------------------ types

    /// Parses a type. A '(' at index `limit` is left alone, because it opens
    /// the parameters of an inline function.
    Node* parseType(uint32_t limit = none) {
        const uint32_t first = position;
        const bool isCapturing = accept(TokenKind::Capturing);
        Node* type = parsePrefixType();
        FunctionType* function = nullptr;
        while (at(TokenKind::LeftParen) && position != limit) {
            advance();
            function = make<FunctionType>();
            function->result = type;
            std::vector<Node*> parameters;
            if (!at(TokenKind::RightParen)) {
                do {
                    parameters.push_back(parseType());
                } while (accept(TokenKind::Comma));
            }
            expect(TokenKind::RightParen);
            function->parameters = arena.copy(parameters);
            type = finish(function, first);
        }
        if (isCapturing) {
            if (function != nullptr) {
                function->isCapturing = true;
            } else if (position == limit) {
                error(tokens[first].range, "an inline function is written without 'capturing'");
            } else {
                error(tokens[first].range, "'capturing' goes before the type of a function", "for example 'capturing bool(int32)'");
            }
        }
        return type;
    }

    Node* parsePrefixType() {
        const DepthGuard guard(depth);
        if (tooDeep()) {
            return errorNode();
        }
        const uint32_t first = position;
        switch (current()) {
        case TokenKind::Star: {
            advance();
            auto* pointer = make<PointerType>();
            pointer->isMutable = accept(TokenKind::Var);
            pointer->target = parsePrefixType();
            return finish(pointer, first);
        }
        case TokenKind::LeftBracket: {
            advance();
            if (accept(TokenKind::RightBracket)) {
                auto* slice = make<SliceType>();
                slice->isMutable = accept(TokenKind::Var);
                slice->element = parsePrefixType();
                return finish(slice, first);
            }
            auto* array = make<ArrayType>();
            array->length = parseExpr();
            expect(TokenKind::RightBracket);
            array->element = parsePrefixType();
            return finish(array, first);
        }
        case TokenKind::Question:
        case TokenKind::QuestionQuestion: {
            const bool twice = at(TokenKind::QuestionQuestion);
            advance();
            auto* optional = make<OptionalType>();
            optional->value = parsePrefixType();
            finish(optional, first);
            if (twice) {
                auto* outer = make<OptionalType>();
                outer->value = optional;
                return finish(outer, first);
            }
            return optional;
        }
        case TokenKind::Bang: {
            advance();
            auto* result = make<ResultType>();
            result->value = parsePrefixType();
            return finish(result, first);
        }
        case TokenKind::LeftParen: {
            advance();
            Node* type = parseType();
            expect(TokenKind::RightParen);
            return type;
        }
        case TokenKind::Name: {
            Node* named = parseNamedType();
            if (accept(TokenKind::Bang)) {
                auto* result = make<ResultType>();
                result->error = named;
                result->value = parsePrefixType();
                return finish(result, first);
            }
            return named;
        }
        default:
            errorExpected("a type");
            return errorNode();
        }
    }

    Node* parseNamedType() {
        const uint32_t first = position;
        auto* named = make<NamedType>();
        std::vector<Name> path{parseName("a type name")};
        while (at(TokenKind::Dot)) {
            advance();
            path.push_back(parseName("a type name"));
        }
        named->path = arena.copy(path);
        if (at(TokenKind::Less)) {
            named->arguments = parseGenericArguments();
        }
        return finish(named, first);
    }

    List<Node*> parseGenericArguments() {
        std::vector<Node*> arguments;
        expect(TokenKind::Less);
        do {
            switch (current()) {
            case TokenKind::Integer:
            case TokenKind::Character:
            case TokenKind::True:
            case TokenKind::False: arguments.push_back(parseLiteral()); break;
            default: arguments.push_back(parseType());
            }
        } while (accept(TokenKind::Comma));
        expect(TokenKind::Greater);
        return arena.copy(arguments);
    }

    // ------------------------------------------------------------ expressions

    Node* parseExpr() {
        const DepthGuard guard(depth);
        if (tooDeep()) {
            return errorNode();
        }
        if (Node* special = parseSpecialExpr()) {
            return special;
        }
        const uint32_t first = position;
        return parseExprAfter(parseBinary(orLevel), first);
    }

    /// Expressions that only stand alone, never as an operand.
    Node* parseSpecialExpr() {
        const uint32_t first = position;
        if (at(TokenKind::Switch)) {
            return parseSwitch();
        }
        if (accept(TokenKind::If)) {
            auto* node = make<IfExpr>();
            node->condition = parseCondition();
            node->thenValue = parseExpr();
            if (!at(TokenKind::Else)) {
                errorExpected("'else'", "an 'if' that gives a value needs both branches");
            }
            accept(TokenKind::Else);
            node->elseValue = parseExpr();
            return finish(node, first);
        }
        if (accept(TokenKind::Struct)) {
            auto* node = make<StructExpr>();
            node->members = parseMembers(true);
            return finish(node, first);
        }
        if (const uint32_t open = scanInlineFunction(); open != none) {
            auto* node = make<InlineFunction>();
            node->result = parseType(open);
            node->parameters = parseParameters();
            node->body = parseBlock();
            return finish(node, first);
        }
        return nullptr;
    }

    /// Parses `??` and `catch` after an operand that is already parsed.
    Node* parseExprAfter(Node* value, uint32_t first) {
        value = parseCoalesceAfter(value, first);
        if (accept(TokenKind::Catch)) {
            auto* node = make<CatchExpr>();
            node->value = value;
            node->error = parseErrorName();
            node->fallback = at(TokenKind::LeftBrace) ? parseBlock() : startsJump() ? parseJump() : parseExpr();
            return finish(node, first);
        }
        return value;
    }

    Node* parseCoalesceAfter(Node* left, uint32_t first) {
        // `??` groups to the right. The operands are collected first, so a
        // long chain does not use up the stack.
        std::vector<std::pair<Node*, uint32_t>> operands{{left, first}};
        while (accept(TokenKind::QuestionQuestion)) {
            const uint32_t begin = position;
            if (startsJump()) {
                operands.emplace_back(parseJump(), begin);
                break;
            }
            operands.emplace_back(parseBinary(orLevel), begin);
        }
        Node* result = operands.back().first;
        for (size_t i = operands.size() - 1; i-- > 0;) {
            auto* node = make<BinaryExpr>();
            node->op = BinaryOperator::Coalesce;
            node->left = operands[i].first;
            node->right = result;
            result = finish(node, operands[i].second);
        }
        return result;
    }

    Name parseErrorName() {
        expect(TokenKind::LeftParen, "write 'catch (e)', or 'catch (_)' to ignore the error");
        const Name name = parseName("a name for the error");
        expect(TokenKind::RightParen);
        return name;
    }

    struct Operator {
        BinaryOperator op;
        int level;
        uint32_t tokenCount = 1;
    };
    static constexpr int orLevel = 1;
    static constexpr int andLevel = 2;
    static constexpr int compareLevel = 3;

    std::optional<Operator> currentOperator() const {
        using enum BinaryOperator;
        switch (current()) {
        case TokenKind::OrOr: return Operator{Or, orLevel};
        case TokenKind::AndAnd: return Operator{And, andLevel};
        case TokenKind::EqualEqual: return Operator{Equal, compareLevel};
        case TokenKind::NotEqual: return Operator{NotEqual, compareLevel};
        case TokenKind::Less: return Operator{Less, compareLevel};
        case TokenKind::LessEqual: return Operator{LessEqual, compareLevel};
        case TokenKind::GreaterEqual: return Operator{GreaterEqual, compareLevel};
        case TokenKind::Greater:
            if (adjacent(position) && peek() == TokenKind::Greater) {
                return Operator{ShiftRight, 7, 2};
            }
            if (atShiftRightAssign()) {
                return std::nullopt;
            }
            return Operator{Greater, compareLevel};
        case TokenKind::Pipe: return Operator{BitOr, 4};
        case TokenKind::Caret: return Operator{BitXor, 5};
        case TokenKind::Amp: return Operator{BitAnd, 6};
        case TokenKind::ShiftLeft: return Operator{ShiftLeft, 7};
        case TokenKind::Plus: return Operator{Add, 8};
        case TokenKind::Minus: return Operator{Subtract, 8};
        case TokenKind::WrapPlus: return Operator{WrapAdd, 8};
        case TokenKind::WrapMinus: return Operator{WrapSubtract, 8};
        case TokenKind::Star: return Operator{Multiply, 9};
        case TokenKind::Slash: return Operator{Divide, 9};
        case TokenKind::Percent: return Operator{Remainder, 9};
        case TokenKind::WrapStar: return Operator{WrapMultiply, 9};
        default: return std::nullopt;
        }
    }
    bool atShiftRightAssign() const {
        return at(TokenKind::Greater) && adjacent(position) && peek() == TokenKind::GreaterEqual;
    }

    Node* parseBinary(int minimum) {
        const uint32_t first = position;
        Node* left = parseUnary();
        bool compared = false;
        while (true) {
            const auto next = currentOperator();
            if (!next || next->level < minimum) {
                return left;
            }
            if (next->level == compareLevel) {
                if (compared) {
                    errorHere("comparisons cannot be chained", "write 'a < b && b < c'");
                    return left;
                }
                compared = true;
            } else if (next->level < compareLevel) {
                compared = false;
            }
            position += next->tokenCount;
            auto* node = make<BinaryExpr>();
            node->op = next->op;
            node->left = left;
            node->right = parseBinary(next->level + 1);
            left = finish(node, first);
        }
    }

    Node* parseUnary() {
        const DepthGuard guard(depth);
        if (tooDeep()) {
            return errorNode();
        }
        const uint32_t first = position;
        UnaryOperator op;
        switch (current()) {
        case TokenKind::Minus: op = UnaryOperator::Negate; break;
        case TokenKind::Bang: op = UnaryOperator::Not; break;
        case TokenKind::Tilde: op = UnaryOperator::Complement; break;
        case TokenKind::Star: op = UnaryOperator::Dereference; break;
        case TokenKind::Amp:
            op = peek() == TokenKind::Var ? UnaryOperator::MutableAddress : UnaryOperator::Address;
            break;
        case TokenKind::Try: op = UnaryOperator::Try; break;
        case TokenKind::Comptime: op = UnaryOperator::Comptime; break;
        case TokenKind::Unsafe: op = UnaryOperator::Unsafe; break;
        default: return parsePostfix();
        }
        advance();
        if (op == UnaryOperator::MutableAddress) {
            advance();
        }
        auto* node = make<UnaryExpr>();
        node->op = op;
        node->operand = parseUnary();
        return finish(node, first);
    }

    Node* parsePostfix() {
        const uint32_t first = position;
        Node* value = parsePrimary();
        while (true) {
            if (accept(TokenKind::Dot)) {
                auto* node = make<MemberExpr>();
                node->base = value;
                node->name = parseWord("a member name");
                if (atGenericArguments()) {
                    node->arguments = parseGenericArguments();
                }
                value = finish(node, first);
            } else if (at(TokenKind::LeftParen)) {
                auto* node = make<CallExpr>();
                node->callee = value;
                node->arguments = parseArguments();
                value = finish(node, first);
            } else if (accept(TokenKind::LeftBracket)) {
                value = parseIndexAfter(value, first);
            } else {
                return value;
            }
        }
    }

    List<Node*> parseArguments() {
        std::vector<Node*> arguments;
        expect(TokenKind::LeftParen);
        while (!at(TokenKind::RightParen)) {
            arguments.push_back(parseExpr());
            if (!accept(TokenKind::Comma)) {
                break;
            }
        }
        expect(TokenKind::RightParen);
        return arena.copy(arguments);
    }

    Node* parseIndexAfter(Node* base, uint32_t first) {
        Node* low = nullptr;
        if (!at(TokenKind::Range)) {
            const uint32_t begin = position;
            const bool hasParens = at(TokenKind::LeftParen); // An `if` without them takes all that follows.
            low = parseSpecialExpr();
            if (low == nullptr) {
                low = parseBinary(orLevel);
                if (!at(TokenKind::Range)) {
                    low = parseExprAfter(low, begin);
                }
            }
            if (!at(TokenKind::Range) || (low->kind == NodeKind::IfExpr && !hasParens)) {
                auto* node = make<IndexExpr>();
                node->base = base;
                node->index = low;
                expect(TokenKind::RightBracket);
                return finish(node, first);
            }
        }
        accept(TokenKind::Range);
        auto* node = make<SliceExpr>();
        node->base = base;
        node->low = low;
        node->high = at(TokenKind::RightBracket) ? nullptr : parseBinary(orLevel);
        expect(TokenKind::RightBracket);
        return finish(node, first);
    }

    Node* parseLiteral() {
        const uint32_t first = position;
        auto* node = make<LiteralExpr>();
        node->literal = current();
        advance();
        return finish(node, first);
    }

    Node* parsePrimary() {
        const uint32_t first = position;
        switch (current()) {
        case TokenKind::Name: {
            const uint32_t end = scanNamed(position);
            if (kind(end) == TokenKind::LeftBrace) {
                return parseStructLiteral();
            }
            auto* node = make<NameExpr>();
            node->name = takeName();
            if (atGenericArguments()) {
                node->arguments = parseGenericArguments();
            }
            return finish(node, first);
        }
        case TokenKind::Self:
            advance();
            return finish(make<SelfExpr>(), first);
        case TokenKind::Integer:
        case TokenKind::Float:
        case TokenKind::Character:
        case TokenKind::String:
        case TokenKind::RawString:
        case TokenKind::True:
        case TokenKind::False:
        case TokenKind::Null: return parseLiteral();
        case TokenKind::LeftParen: {
            advance();
            Node* inner = parseExpr();
            expect(TokenKind::RightParen);
            return inner;
        }
        case TokenKind::Dot: {
            advance();
            auto* node = make<VariantExpr>();
            node->name = parseName("the name of an enum value");
            return finish(node, first);
        }
        case TokenKind::LeftBracket: return parseArray();
        case TokenKind::Switch:
        case TokenKind::If:
        case TokenKind::Struct:
            errorHere(std::format("{} cannot be part of a larger expression", describe(current())),
                      "put it in parentheses");
            return errorNode();
        case TokenKind::AndAnd:
            errorHere("expected an expression, found '&&'", "there is no address of an address");
            return errorNode();
        case TokenKind::Plus:
            if (position > 0 && kind(position - 1) == TokenKind::Plus) {
                errorHere("there is no '++' operator", "write '+= 1' as a statement of its own");
            } else {
                errorHere("there is no '+' sign", "leave it out");
            }
            return errorNode();
        default: errorExpected("an expression"); return errorNode();
        }
    }

    Node* parseArray() {
        const uint32_t first = position;
        advance();
        std::vector<Node*> elements;
        while (!at(TokenKind::RightBracket)) {
            elements.push_back(parseExpr());
            if (elements.size() == 1 && accept(TokenKind::Semicolon)) {
                auto* fill = make<ArrayFill>();
                fill->value = elements[0];
                fill->count = parseExpr();
                expect(TokenKind::RightBracket);
                return finish(fill, first);
            }
            if (!accept(TokenKind::Comma)) {
                break;
            }
        }
        expect(TokenKind::RightBracket);
        auto* node = make<ArrayLiteral>();
        node->elements = arena.copy(elements);
        return finish(node, first);
    }

    Node* parseStructLiteral() {
        const uint32_t first = position;
        auto* node = make<StructLiteral>();
        node->type = parseNamedType();
        expect(TokenKind::LeftBrace);
        std::vector<FieldValue> fields;
        while (!at(TokenKind::RightBrace)) {
            FieldValue field;
            field.name = parseWord("a field name");
            expect(TokenKind::Assign, "every value names its field, as in 'Point { x = 1 }'");
            field.value = parseExpr();
            fields.push_back(field);
            if (!accept(TokenKind::Comma)) {
                break;
            }
        }
        expect(TokenKind::RightBrace);
        node->fields = arena.copy(fields);
        return finish(node, first);
    }

    // ------------------------------------------------------------ switch

    Node* parseSwitch() {
        const uint32_t first = position;
        advance();
        auto* node = make<SwitchExpr>();
        node->subject = parseCondition();
        expect(TokenKind::LeftBrace);
        std::vector<SwitchArm> arms;
        while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfFile) && !panicking) {
            SwitchArm arm;
            arm.patterns = parsePatterns();
            expect(TokenKind::Arrow);
            const bool isBlock = at(TokenKind::LeftBrace);
            arm.body = isBlock ? parseBlock() : startsJump() ? parseJump() : parseExpr();
            arms.push_back(arm);
            if (!accept(TokenKind::Comma) && !isBlock && !at(TokenKind::RightBrace)) {
                errorExpected("',' or '}'", "a case that is not a block ends with ','");
            }
        }
        expect(TokenKind::RightBrace);
        node->arms = arena.copy(arms);
        return finish(node, first);
    }

    List<Pattern> parsePatterns() {
        std::vector<Pattern> patterns;
        if (accept(TokenKind::Else)) {
            patterns.push_back({});
            return arena.copy(patterns);
        }
        do {
            Pattern pattern;
            if (accept(TokenKind::Dot)) {
                pattern.kind = Pattern::Kind::Variant;
                pattern.variant = parseName("the name of an enum value");
                if (accept(TokenKind::LeftParen)) {
                    std::vector<Binding> bindings;
                    do {
                        bindings.push_back(parseBinding());
                    } while (accept(TokenKind::Comma));
                    expect(TokenKind::RightParen);
                    pattern.bindings = arena.copy(bindings);
                }
            } else {
                pattern.kind = Pattern::Kind::Constant;
                pattern.low = parsePatternConstant();
                if (accept(TokenKind::RangeInclusive)) {
                    pattern.kind = Pattern::Kind::Range;
                    pattern.high = parsePatternConstant();
                } else if (at(TokenKind::Range)) {
                    errorHere("a range in a case includes its end", "write '..='");
                }
            }
            patterns.push_back(pattern);
        } while (accept(TokenKind::Comma));
        return arena.copy(patterns);
    }

    Node* parsePatternConstant() {
        const uint32_t first = position;
        switch (current()) {
        case TokenKind::Minus: {
            advance();
            auto* node = make<UnaryExpr>();
            node->op = UnaryOperator::Negate;
            if (at(TokenKind::Integer)) {
                node->operand = parseLiteral();
            } else {
                errorExpected("a whole number");
                node->operand = errorNode();
            }
            return finish(node, first);
        }
        case TokenKind::Integer:
        case TokenKind::Character:
        case TokenKind::String:
        case TokenKind::True:
        case TokenKind::False:
        case TokenKind::Null: return parseLiteral();
        case TokenKind::Name: {
            auto* name = make<NameExpr>();
            name->name = takeName();
            Node* value = finish(name, first);
            while (accept(TokenKind::Dot)) {
                auto* member = make<MemberExpr>();
                member->base = value;
                member->name = parseName("a name");
                value = finish(member, first);
            }
            return value;
        }
        default: errorExpected("a case, such as '.Red', a constant or 'else'"); return errorNode();
        }
    }

    Binding parseBinding() {
        Binding binding;
        if (accept(TokenKind::Star)) {
            binding.kind = accept(TokenKind::Var) ? BindingKind::MutablePointer : BindingKind::Pointer;
        }
        binding.name = parseName("a name");
        return binding;
    }

    // ------------------------------------------------------------ statements

    Node* parseCondition() {
        expect(TokenKind::LeftParen);
        Node* value = parseExpr();
        if (at(TokenKind::Assign)) {
            errorHere("a condition cannot assign", "write '==' to compare");
            advance();
            parseExpr();
        }
        expect(TokenKind::RightParen);
        return value;
    }

    Block* parseBlock() {
        const uint32_t first = position;
        auto* block = make<Block>();
        const DepthGuard guard(depth);
        if (tooDeep() || !expect(TokenKind::LeftBrace)) {
            return finish(block, first);
        }
        std::vector<Node*> statements;
        while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfFile)) {
            const uint32_t start = position;
            statements.push_back(parseStatement());
            recover(start);
        }
        if (accept(TokenKind::RightBrace)) {
            panicking = false;
        } else {
            error(tokens[first].range, "this '{' is never closed");
        }
        block->statements = arena.copy(statements);
        return finish(block, first);
    }

    /// The body of an `if` or a loop.
    Block* parseBody() {
        if (!at(TokenKind::LeftBrace)) {
            errorExpected("'{'", "a body always has braces");
        }
        return parseBlock();
    }

    Node* parseStatement() {
        const uint32_t first = position;
        switch (current()) {
        case TokenKind::LeftBrace: return parseBlock();
        case TokenKind::Val:
        case TokenKind::Var: return withSemicolon(parseLocal(), first);
        case TokenKind::If: return parseIf();
        case TokenKind::Switch: return parseSwitch();
        case TokenKind::While:
        case TokenKind::For: return parseLoop({});
        case TokenKind::Return:
        case TokenKind::Fail:
        case TokenKind::Break:
        case TokenKind::Continue: return withSemicolon(parseJump(), first);
        case TokenKind::Defer:
        case TokenKind::ErrDefer: {
            auto* node = make<DeferStmt>();
            node->onErrorOnly = at(TokenKind::ErrDefer);
            advance();
            if (at(TokenKind::LeftBrace)) {
                node->body = parseBlock();
                return finish(node, first);
            }
            node->body = parseSimple();
            return withSemicolon(node, first);
        }
        case TokenKind::Unsafe:
            if (peek() == TokenKind::LeftBrace || peek() == TokenKind::Asm) {
                advance();
                auto* node = make<UnsafeStmt>();
                node->body = at(TokenKind::Asm) ? parseAsm() : parseBlock();
                return finish(node, first);
            }
            return withSemicolon(parseSimple(), first);
        case TokenKind::Asm: return parseAsm();
        case TokenKind::Comptime: return parseComptime();
        case TokenKind::Else:
            errorHere("this 'else' has no 'if'");
            return errorNode();
        case TokenKind::Semicolon:
            errorHere("there is no statement before this ';'", "remove it");
            return errorNode();
        case TokenKind::Name:
            if (peek() == TokenKind::Colon) {
                const Name label = takeName();
                advance();
                if (!at(TokenKind::While) && !at(TokenKind::For)) {
                    errorExpected("'while' or 'for'", "only loops have labels");
                    return errorNode();
                }
                return parseLoop(label);
            }
            break;
        default: break;
        }
        if (atDeclaration()) {
            return withSemicolon(parseLocal(), first);
        }
        return withSemicolon(parseSimple(), first);
    }

    template <typename T>
    Node* withSemicolon(T* node, uint32_t first) {
        if (at(TokenKind::Plus) && peek() == TokenKind::Plus) {
            errorHere("there is no '++' operator", "write '+= 1'");
        } else if (at(TokenKind::Minus) && peek() == TokenKind::Minus) {
            errorHere("there is no '--' operator", "write '-= 1'");
        } else if (at(TokenKind::Question)) {
            errorHere("there is no '? :' operator", "write 'if (condition) a else b'");
        }
        if (expect(TokenKind::Semicolon)) {
            panicking = false;
        }
        return finish(node, first);
    }

    Node* parseLocal() {
        const uint32_t first = position;
        auto* node = make<LocalStmt>();
        const bool isVal = accept(TokenKind::Val);
        node->isMutable = !isVal && accept(TokenKind::Var);
        const bool inferred = isVal || (node->isMutable && at(TokenKind::Name) &&
                                        (peek() == TokenKind::Assign || peek() == TokenKind::Semicolon));
        if (!inferred) {
            node->type = parseType();
        }
        node->name = parseName("a variable name");
        parseInitializer(node->name, node->value, isVal);
        return finish(node, first);
    }

    void parseInitializer(const Name& name, Node*& value, bool isVal) {
        if (accept(TokenKind::Assign)) {
            value = parseExpr();
            return;
        }
        value = errorNode();
        if (at(TokenKind::Semicolon)) {
            errorHere(std::format("'{}' needs a value", name.text), "add '= ...' after the name");
        } else if (at(TokenKind::LeftParen)) {
            errorHere("a function cannot be declared inside a function",
                      "use an inline function, or move it out");
        } else if (at(TokenKind::LeftBracket)) {
            errorExpected("'='", "the size comes before the element type, as in '[4]int32 name'");
        } else if (isVal && at(TokenKind::Name)) {
            errorExpected("'='", "leave out 'val' when you write the type");
        } else if (at(TokenKind::Comma)) {
            errorExpected("'='", "declare each variable in its own statement");
        } else {
            errorExpected("'='");
        }
    }

    std::optional<BinaryOperator> compoundOperator() const {
        using enum BinaryOperator;
        switch (current()) {
        case TokenKind::PlusAssign: return Add;
        case TokenKind::MinusAssign: return Subtract;
        case TokenKind::StarAssign: return Multiply;
        case TokenKind::SlashAssign: return Divide;
        case TokenKind::PercentAssign: return Remainder;
        case TokenKind::AmpAssign: return BitAnd;
        case TokenKind::PipeAssign: return BitOr;
        case TokenKind::CaretAssign: return BitXor;
        case TokenKind::ShiftLeftAssign: return ShiftLeft;
        case TokenKind::WrapPlusAssign: return WrapAdd;
        case TokenKind::WrapMinusAssign: return WrapSubtract;
        case TokenKind::WrapStarAssign: return WrapMultiply;
        case TokenKind::Greater:
            return atShiftRightAssign() ? std::optional(ShiftRight) : std::nullopt;
        default: return std::nullopt;
        }
    }

    /// An assignment, or a call used as a statement.
    Node* parseSimple() {
        const uint32_t first = position;
        const bool isTry = at(TokenKind::Try);
        const bool isUnsafe = at(TokenKind::Unsafe);
        if (isTry || isUnsafe) {
            advance();
        }
        const uint32_t inner = position;
        const bool isDereference = !isTry && !isUnsafe && at(TokenKind::Star);
        Node* value = isDereference ? parseUnary() : parsePostfix();

        if (!isTry && !isUnsafe) {
            const auto op = compoundOperator();
            if (op || at(TokenKind::Assign)) {
                position += atShiftRightAssign() ? 2 : 1;
                auto* node = make<AssignStmt>();
                node->target = value;
                node->isCompound = op.has_value();
                node->op = op.value_or(BinaryOperator::Add);
                node->value = parseExpr();
                return finish(node, first);
            }
        }
        if (value->kind != NodeKind::CallExpr) {
            explainBadStatement(value, inner);
            return errorNode();
        }
        if (isTry || isUnsafe) {
            auto* node = make<UnaryExpr>();
            node->op = isTry ? UnaryOperator::Try : UnaryOperator::Unsafe;
            node->operand = value;
            value = finish(node, first);
        }
        if (at(TokenKind::Catch) && !isUnsafe) {
            advance();
            auto* node = make<CatchExpr>();
            node->value = value;
            node->error = parseErrorName();
            if (startsJump()) {
                node->fallback = parseJump();
            } else {
                if (!at(TokenKind::LeftBrace)) {
                    errorExpected("'{'", "the result of this call is not used, so handle the error in a block");
                }
                node->fallback = parseBlock();
            }
            value = finish(node, first);
        }
        auto* node = make<CallStmt>();
        node->call = value;
        return finish(node, first);
    }

    void explainBadStatement(const Node* value, uint32_t first) {
        if (panicking) {
            return;
        }
        const bool plus = at(TokenKind::Plus) && peek() == TokenKind::Plus;
        const bool minus = at(TokenKind::Minus) && peek() == TokenKind::Minus;
        if (plus || minus) {
            errorHere(std::format("there is no '{}' operator", plus ? "++" : "--"),
                      std::format("write '{} 1'", plus ? "+=" : "-="));
        } else if (value->kind == NodeKind::NameExpr && at(TokenKind::Star) &&
                   peek() == TokenKind::Name && peek(2) == TokenKind::Assign) {
            errorHere("the '*' of a pointer type comes first",
                      std::format("write '*{} {}'", text(first), text(position + 1)));
        } else {
            error({tokens[first].range.begin, tokens[std::max(position, first + 1) - 1].range.end},
                  "an expression alone is not a statement",
                  "use its value, or write '_ = ...' to discard it");
        }
    }

    bool startsJump() const {
        return at(TokenKind::Return) || at(TokenKind::Fail) || at(TokenKind::Break) ||
               at(TokenKind::Continue);
    }

    Node* parseJump() {
        const uint32_t first = position;
        auto* node = make<JumpExpr>();
        switch (current()) {
        case TokenKind::Return:
            advance();
            node->jump = JumpKind::Return;
            if (!endsValue()) {
                node->value = parseExpr();
            }
            break;
        case TokenKind::Fail:
            advance();
            node->jump = JumpKind::Fail;
            node->value = parseExpr();
            break;
        default:
            node->jump = at(TokenKind::Break) ? JumpKind::Break : JumpKind::Continue;
            advance();
            if (at(TokenKind::Name)) {
                node->label = takeName();
            }
        }
        return finish(node, first);
    }
    bool endsValue() const {
        switch (current()) {
        case TokenKind::Semicolon:
        case TokenKind::Comma:
        case TokenKind::RightBrace:
        case TokenKind::RightParen:
        case TokenKind::RightBracket:
        case TokenKind::EndOfFile: return true;
        // After `x ?? return`, a `catch` or a range belongs to the outside.
        case TokenKind::Catch: return true;
        default: return false;
        }
    }

    Node* parseIf() {
        // A loop, so a long `else if` chain does not use up the stack.
        std::vector<IfStmt*> chain;
        while (true) {
            const uint32_t begin = position;
            accept(TokenKind::If);
            auto* node = make<IfStmt>();
            node->condition = parseCondition();
            node->thenBody = parseBody();
            node->firstToken = begin;
            if (!chain.empty()) {
                chain.back()->elseBody = node;
            }
            chain.push_back(node);
            if (panicking || !accept(TokenKind::Else)) {
                break;
            }
            if (!at(TokenKind::If)) {
                node->elseBody = parseBody();
                break;
            }
        }
        // From the inside out, so that the height of the chain is counted.
        for (size_t i = chain.size(); i-- > 0;) {
            finish(chain[i], chain[i]->firstToken);
        }
        return chain.front();
    }

    Node* parseLoop(Name label) {
        const uint32_t first = label ? label.token : position;
        if (accept(TokenKind::While)) {
            auto* node = make<WhileStmt>();
            node->label = label;
            node->condition = parseCondition();
            node->body = parseBody();
            return finish(node, first);
        }
        accept(TokenKind::For);
        auto* node = make<ForStmt>();
        node->label = label;
        if (const uint32_t end = endOfThreePartLoop(); end != none) {
            errorHere("a 'for' loop has no three-part form",
                      "write 'for (i in 0..10)', or use 'while'");
            position = end;
            node->sequence = errorNode();
            node->body = parseBody();
            return finish(node, first);
        }
        expect(TokenKind::LeftParen);
        if (at(TokenKind::Name) && peek() == TokenKind::Comma) {
            node->index = takeName();
            advance();
        }
        node->item = parseBinding();
        if (!at(TokenKind::In)) {
            errorExpected("'in'", "a 'for' loop is written 'for (item in items)' or 'for (i in 0..10)'");
        }
        accept(TokenKind::In);
        parseSequence(*node);
        expect(TokenKind::RightParen);
        node->body = parseBody();
        return finish(node, first);
    }

    /// If the parentheses here hold a loop as C writes it, the index after them.
    uint32_t endOfThreePartLoop() const {
        if (!at(TokenKind::LeftParen) || closingOf(position) == none) {
            return none;
        }
        for (uint32_t i = position + 1; i < closingOf(position); ++i) {
            if (kind(i) == TokenKind::Semicolon) {
                return closingOf(position) + 1;
            }
            if (closingOf(i) != none) {
                i = closingOf(i);
            }
        }
        return none;
    }

    void parseSequence(ForStmt& loop) {
        const uint32_t first = position;
        loop.sequence = parseSpecialExpr();
        if (loop.sequence != nullptr) {
            return;
        }
        loop.sequence = parseBinary(orLevel);
        if (at(TokenKind::Range) || at(TokenKind::RangeInclusive)) {
            loop.isRange = true;
            loop.isInclusive = at(TokenKind::RangeInclusive);
            advance();
            loop.rangeEnd = parseBinary(orLevel);
        } else {
            loop.sequence = parseExprAfter(loop.sequence, first);
        }
    }

    Node* parseComptime() {
        const uint32_t first = position;
        advance();
        auto* node = make<ComptimeStmt>();
        switch (current()) {
        case TokenKind::LeftBrace: node->body = parseBlock(); return finish(node, first);
        case TokenKind::If: node->body = parseIf(); return finish(node, first);
        case TokenKind::While:
        case TokenKind::For: node->body = parseLoop({}); return finish(node, first);
        default:
            if (!at(TokenKind::Val) && !at(TokenKind::Var) && !atDeclaration()) {
                errorExpected("a block, 'if', a loop or a variable after 'comptime'");
                return errorNode();
            }
            node->body = parseLocal();
            return withSemicolon(node, first);
        }
    }

    Node* parseAsm() {
        const uint32_t first = position;
        advance();
        auto* node = make<AsmStmt>();
        expect(TokenKind::LeftParen);
        node->code = position;
        if (!accept(TokenKind::RawString)) {
            expect(TokenKind::String);
        }
        expect(TokenKind::RightParen);
        if (accept(TokenKind::LeftBrace)) {
            std::vector<AsmOperand> operands;
            while (!at(TokenKind::RightBrace)) {
                operands.push_back(parseAsmOperand());
                if (!accept(TokenKind::Comma)) {
                    break;
                }
            }
            expect(TokenKind::RightBrace);
            node->operands = arena.copy(operands);
        }
        return withSemicolon(node, first);
    }

    AsmOperand parseAsmOperand() {
        AsmOperand operand;
        const std::string_view word = text(position);
        if (at(TokenKind::In)) {
            operand.kind = AsmOperand::Kind::In;
        } else if (at(TokenKind::Name) && word == "out") {
            operand.kind = AsmOperand::Kind::Out;
        } else if (at(TokenKind::Name) && word == "inout") {
            operand.kind = AsmOperand::Kind::InOut;
        } else if (at(TokenKind::Name) && word == "clobber") {
            operand.kind = AsmOperand::Kind::Clobber;
        } else {
            errorExpected("'in', 'out', 'inout' or 'clobber'");
            operand.value = errorNode();
            return operand;
        }
        advance();
        expect(TokenKind::LeftParen);
        operand.place = position;
        expect(TokenKind::String);
        expect(TokenKind::RightParen);
        if (operand.kind != AsmOperand::Kind::Clobber) {
            operand.value = parseExpr();
        }
        return operand;
    }

    // ------------------------------------------------------------ declarations

    List<Attribute> parseAttributes() {
        std::vector<Attribute> attributes;
        while (at(TokenKind::Attribute)) {
            Attribute attribute;
            const bool hasArguments = adjacent(position) && peek() == TokenKind::LeftParen;
            attribute.name = takeName();
            if (hasArguments) {
                attribute.arguments = parseArguments();
                if (attribute.arguments.empty()) {
                    error(tokens[attribute.name.token].range, "these parentheses are empty",
                          "remove them");
                }
            }
            attributes.push_back(attribute);
        }
        return arena.copy(attributes);
    }

    Modifiers parseModifiers() {
        Modifiers modifiers;
        modifiers.attributes = parseAttributes();
        modifiers.isPublic = accept(TokenKind::Pub);
        return modifiers;
    }

    /// A declaration in a file, or in an `extern` block when `topLevel` is false.
    Node* parseItem(bool topLevel) {
        const uint32_t first = position;
        const Modifiers modifiers = parseModifiers();
        const bool plain = position == first;
        const TokenKind start = current();

        const bool isExternBlock = start == TokenKind::Extern && peek() == TokenKind::String &&
                                   peek(2) == TokenKind::LeftBrace;
        if (start == TokenKind::Import || start == TokenKind::Test || start == TokenKind::Comptime ||
            isExternBlock) {
            if (!topLevel) {
                errorHere(std::format("{} is not allowed inside 'extern'", describe(start)));
            } else if (!modifiers.attributes.empty() || (!plain && start != TokenKind::Import)) {
                error(tokens[first].range, std::format("{} cannot stand before {}",
                                                       describe(kind(first)), describe(start)));
            }
        }
        switch (start) {
        case TokenKind::Import: return parseImport(modifiers, first);
        case TokenKind::Test: {
            advance();
            auto* node = make<TestDecl>();
            node->name = position;
            expect(TokenKind::String, "a test has a name, as in 'test \"adds numbers\"'");
            node->body = parseBlock();
            return finish(node, first);
        }
        case TokenKind::Comptime: {
            advance();
            auto* node = make<ComptimeDecl>();
            node->body = parseBlock();
            return finish(node, first);
        }
        case TokenKind::Struct:
        case TokenKind::Enum:
        case TokenKind::Resource: return parseStructOrEnum(modifiers, first);
        case TokenKind::Union: return parseUnion(modifiers, first);
        case TokenKind::Interface: return parseInterface(modifiers, first);
        case TokenKind::Type: return parseAlias(modifiers, first);
        case TokenKind::Val:
        case TokenKind::Var: return parseGlobal(modifiers, first, !topLevel);
        case TokenKind::Extern:
            if (isExternBlock) {
                return parseExternBlock();
            }
            advance();
            {
                const uint32_t language = position;
                expect(TokenKind::String, "name the language, as in 'extern \"C\"'");
                return parseFunction(modifiers, first, language, FunctionPlace::Module);
            }
        case TokenKind::Unsafe: return parseFunction(modifiers, first, 0, FunctionPlace::Module);
        case TokenKind::Semicolon:
            errorHere("there is no declaration before this ';'", "remove it");
            return errorNode();
        default: break;
        }
        const uint32_t end = scanType(position);
        if (end == none || kind(end) != TokenKind::Name) {
            errorExpected("a declaration");
            return errorNode();
        }
        if (kind(end + 1) == TokenKind::LeftParen || kind(end + 1) == TokenKind::Less) {
            return parseFunction(modifiers, first, 0, FunctionPlace::Module);
        }
        return parseGlobal(modifiers, first, !topLevel);
    }

    Node* parseImport(const Modifiers& modifiers, uint32_t first) {
        advance();
        if (at(TokenKind::Name) && text(position) == "c" && peek() == TokenKind::String) {
            advance();
            auto* node = make<HeaderImportDecl>();
            node->modifiers = modifiers;
            node->header = position;
            advance();
            expect(TokenKind::As, "give the header a name, as in 'import c \"stdio.h\" as stdio;'");
            node->alias = parseName("a name");
            return withSemicolon(node, first);
        }
        auto* node = make<ImportDecl>();
        node->modifiers = modifiers;
        std::vector<Name> path{parseName("a module name")};
        while (accept(TokenKind::Dot)) {
            path.push_back(parseName("a module name"));
        }
        node->path = arena.copy(path);
        if (accept(TokenKind::As)) {
            node->alias = parseName("a name");
        }
        return withSemicolon(node, first);
    }

    Node* parseExternBlock() {
        const uint32_t first = position;
        advance();
        auto* node = make<ExternBlock>();
        node->language = position;
        advance();
        node->members = parseBraced([this] { return parseItem(false); });
        return finish(node, first);
    }

    /// Declarations between braces, recovering after each one.
    template <typename ParseOne>
    List<Node*> parseBraced(ParseOne parseOne) {
        const uint32_t open = position;
        std::vector<Node*> members;
        if (!expect(TokenKind::LeftBrace)) {
            return {};
        }
        while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfFile)) {
            const uint32_t start = position;
            members.push_back(parseOne());
            recover(start);
        }
        if (accept(TokenKind::RightBrace)) {
            panicking = false;
        } else {
            error(tokens[open].range, "this '{' is never closed");
        }
        return arena.copy(members);
    }

    List<GenericParameter> parseGenericParameters() {
        std::vector<GenericParameter> parameters;
        if (!accept(TokenKind::Less)) {
            return {};
        }
        do {
            GenericParameter parameter;
            const TokenKind next = peek();
            if (at(TokenKind::Name) && (next == TokenKind::Colon || next == TokenKind::Comma ||
                                        next == TokenKind::Greater)) {
                parameter.name = takeName();
                if (accept(TokenKind::Colon)) {
                    std::vector<Node*> bounds;
                    do {
                        bounds.push_back(parseNamedType());
                    } while (accept(TokenKind::Plus));
                    parameter.bounds = arena.copy(bounds);
                }
            } else {
                parameter.type = parseType();
                parameter.name = parseName("a parameter name");
            }
            parameters.push_back(parameter);
        } while (accept(TokenKind::Comma));
        expect(TokenKind::Greater);
        return arena.copy(parameters);
    }

    List<Parameter> parseParameters() {
        std::vector<Parameter> parameters;
        expect(TokenKind::LeftParen);
        while (!at(TokenKind::RightParen)) {
            if (at(TokenKind::Ellipsis)) {
                if (parameters.empty()) {
                    errorHere("'...' needs a parameter before it");
                }
                advance();
                Parameter variadic;
                variadic.kind = Parameter::Kind::Variadic;
                parameters.push_back(variadic);
                break;
            }
            parameters.push_back(parseParameter());
            if (!accept(TokenKind::Comma)) {
                break;
            }
        }
        expect(TokenKind::RightParen);
        return arena.copy(parameters);
    }

    Parameter parseParameter() {
        Parameter parameter;
        using enum Parameter::Kind;
        const uint32_t selfAt = at(TokenKind::Self)                                       ? 0
                                : !at(TokenKind::Star)                                    ? none
                                : peek() == TokenKind::Self                               ? 1
                                : peek() == TokenKind::Var && peek(2) == TokenKind::Self ? 2
                                                                                          : none;
        if (selfAt != none) {
            parameter.kind = selfAt == 0 ? Self : selfAt == 1 ? SelfPointer : SelfMutablePointer;
            position += selfAt;
            parameter.name = takeName();
            return parameter;
        }
        std::vector<Name> attributes;
        while (at(TokenKind::Attribute)) {
            if (adjacent(position) && peek() == TokenKind::LeftParen) {
                errorHere("an attribute of a parameter takes no arguments",
                          "put a space before '(' if it starts a type");
            }
            attributes.push_back(takeName());
        }
        parameter.attributes = arena.copy(attributes);
        if (at(TokenKind::Var)) {
            errorHere("a parameter cannot be mutable", "copy it to a 'var' inside the function");
        }
        parameter.type = parseType();
        parameter.name = parseName("a parameter name");
        if (accept(TokenKind::Assign)) {
            parameter.defaultValue = parseExpr();
        }
        return parameter;
    }

    enum class FunctionPlace { Module, Type, Interface };

    Node* parseFunction(const Modifiers& modifiers, uint32_t first, uint32_t externToken,
                        FunctionPlace place) {
        auto* node = make<FunctionDecl>();
        node->modifiers = modifiers;
        node->externToken = externToken;
        node->isUnsafe = accept(TokenKind::Unsafe);
        node->result = parseType();
        node->name = parseName("a function name");
        if (place != FunctionPlace::Interface) {
            node->generics = parseGenericParameters();
        }
        node->parameters = parseParameters();
        if (place == FunctionPlace::Interface) {
            if (at(TokenKind::LeftBrace)) {
                errorHere("a method of an interface has no body", "write ';' instead");
            }
            return withSemicolon(node, first);
        }
        if (place == FunctionPlace::Module && !panicking && accept(TokenKind::Semicolon)) {
            return finish(node, first);
        }
        node->body = parseBlock();
        return finish(node, first);
    }

    List<Node*> parseBases() {
        std::vector<Node*> bases;
        if (accept(TokenKind::Colon)) {
            do {
                bases.push_back(parseNamedType());
            } while (accept(TokenKind::Comma));
        }
        return arena.copy(bases);
    }

    Node* parseStructOrEnum(const Modifiers& modifiers, uint32_t first) {
        const bool isResource = accept(TokenKind::Resource);
        if (accept(TokenKind::Enum)) {
            auto* node = make<EnumDecl>();
            node->modifiers = modifiers;
            node->isResource = isResource;
            node->name = parseName("a type name");
            node->generics = parseGenericParameters();
            node->bases = parseBases();
            node->members = parseEnumMembers();
            return finish(node, first);
        }
        expect(TokenKind::Struct, "'resource' stands before 'struct' or 'enum'");
        auto* node = make<StructDecl>();
        node->modifiers = modifiers;
        node->isResource = isResource;
        node->name = parseName("a type name");
        node->generics = parseGenericParameters();
        node->bases = parseBases();
        node->members = parseMembers(true);
        return finish(node, first);
    }

    List<Node*> parseMembers(bool methodsAllowed) {
        const DepthGuard guard(depth);
        if (tooDeep()) {
            return {};
        }
        return parseBraced([this, methodsAllowed] { return parseMember(methodsAllowed); });
    }

    Node* parseMember(bool methodsAllowed) {
        const uint32_t first = position;
        const Modifiers modifiers = parseModifiers();
        const uint32_t end = scanType(position);
        const bool isFunction = at(TokenKind::Unsafe) ||
                                (end != none && kind(end) == TokenKind::Name &&
                                 (kind(end + 1) == TokenKind::LeftParen || kind(end + 1) == TokenKind::Less));
        if (isFunction) {
            if (!methodsAllowed) {
                errorHere("a union has no methods");
            }
            return parseFunction(modifiers, first, 0, FunctionPlace::Type);
        }
        if (at(TokenKind::Var) || at(TokenKind::Val)) {
            errorHere(std::format("a field is declared without {}", describe(current())),
                      "a field can change when the variable that holds the struct can");
        }
        auto* node = make<FieldDecl>();
        node->modifiers = modifiers;
        node->type = parseType();
        node->name = parseName("a field name");
        if (accept(TokenKind::Assign)) {
            node->defaultValue = parseExpr();
        }
        return withSemicolon(node, first);
    }

    List<Node*> parseEnumMembers() {
        bool inMethods = false;
        bool needsComma = false;
        return parseBraced([&, this]() -> Node* {
            const uint32_t first = position;
            const bool isMethod = at(TokenKind::Attribute) || at(TokenKind::Pub) ||
                                  at(TokenKind::Unsafe) || atDeclaration();
            if (isMethod) {
                if (needsComma || (!inMethods && first > 0 && kind(first - 1) == TokenKind::LeftBrace)) {
                    errorHere(needsComma ? "expected ',' before the first method"
                                         : "the values of an enum come before its methods");
                }
                inMethods = true;
                return parseMemberFunction();
            }
            if (inMethods) {
                errorHere("the values of an enum come before its methods");
            } else if (needsComma) {
                errorExpected("',' or '}'");
            }
            auto* node = make<VariantDecl>();
            node->name = parseName("the name of an enum value");
            if (at(TokenKind::LeftParen)) {
                node->payload = parseParameters();
                if (node->payload.empty()) {
                    error(tokens[position - 1].range, "these parentheses are empty", "remove them");
                }
            }
            if (accept(TokenKind::Assign)) {
                node->value = parseExpr();
            }
            finish(node, first);
            needsComma = !accept(TokenKind::Comma);
            return node;
        });
    }

    Node* parseMemberFunction() {
        const uint32_t first = position;
        const Modifiers modifiers = parseModifiers();
        return parseFunction(modifiers, first, 0, FunctionPlace::Type);
    }

    Node* parseUnion(const Modifiers& modifiers, uint32_t first) {
        advance();
        auto* node = make<StructDecl>();
        node->isUnion = true;
        node->modifiers = modifiers;
        node->name = parseName("a type name");
        node->generics = parseGenericParameters();
        node->members = parseMembers(false);
        return finish(node, first);
    }

    Node* parseInterface(const Modifiers& modifiers, uint32_t first) {
        advance();
        auto* node = make<InterfaceDecl>();
        node->modifiers = modifiers;
        node->name = parseName("a type name");
        node->generics = parseGenericParameters();
        node->bases = parseBases();
        node->members = parseBraced([this] {
            const uint32_t start = position;
            const Modifiers attributes{.attributes = parseAttributes()};
            return parseFunction(attributes, start, 0, FunctionPlace::Interface);
        });
        return finish(node, first);
    }

    Node* parseAlias(const Modifiers& modifiers, uint32_t first) {
        advance();
        auto* node = make<AliasDecl>();
        node->modifiers = modifiers;
        node->name = parseName("a type name");
        node->generics = parseGenericParameters();
        expect(TokenKind::Assign);
        node->isComputed = accept(TokenKind::Comptime);
        node->target = node->isComputed ? parsePostfix() : parseType();
        return withSemicolon(node, first);
    }

    Node* parseGlobal(const Modifiers& modifiers, uint32_t first, bool isExtern) {
        auto* node = make<GlobalDecl>();
        node->modifiers = modifiers;
        const bool isVal = accept(TokenKind::Val);
        node->isMutable = !isVal && accept(TokenKind::Var);
        const bool inferred = isVal || (node->isMutable && at(TokenKind::Name) &&
                                        (peek() == TokenKind::Assign || peek() == TokenKind::Semicolon));
        if (!inferred) {
            node->type = parseType();
        }
        node->name = parseName("a name");
        if (at(TokenKind::LeftParen)) {
            errorHere("a function cannot be 'var' or 'val'");
        }
        // Without a value, C has the variable.
        if (!isExtern || inferred || !at(TokenKind::Semicolon)) {
            parseInitializer(node->name, node->value, isVal);
        }
        return withSemicolon(node, first);
    }
};

} // namespace

void parse(const SourceFile& file, Diagnostics& diagnostics, SyntaxTree& tree, ParseMode mode) {
    tree.file = &file;
    tree.source = lex(file, diagnostics);
    Parser parser(file, diagnostics, tree);
    tree.items = mode == ParseMode::File ? parser.parseFile() : parser.parseStatements();
}

Node* parseInText(const SourceFile& file, Diagnostics& diagnostics, SyntaxTree& tree, uint32_t first) {
    return Parser(file, diagnostics, tree, first).parseInText();
}

} // namespace crucio
