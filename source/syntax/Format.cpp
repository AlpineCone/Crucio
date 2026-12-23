#include "syntax/Format.h"

#include "syntax/Walk.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace crucio {

namespace {

constexpr size_t step = 4;

/// What a token does with the spaces around it, where its kind does not tell.
enum class Role : uint8_t {
    Normal,
    Operator, ///< Has a space on both sides.
    Rest,     ///< The second part of `>>` or `>>=`.
    Tight,    ///< Has no space on either side.
    Prefix,   ///< Has no space behind it, such as the `]` of `[]T`.
    Label,    ///< The colon behind the name of a loop.
    Start,    ///< The dot of `.Red`. It has no space behind it either.
};

enum class BraceOwner : uint8_t {
    Statement, ///< What is inside is indented like the statement around it.
    Expression ///< What is inside is indented like the line where it begins.
};

struct Brace {
    bool isKnown = false;
    BraceOwner owner = BraceOwner::Expression;
    bool hasStatements = false; ///< Each on its own line, if they do not all fit in one.
    uint32_t statement = 0;     ///< The first token of the statement that it belongs to.
};

/// A token or a comment.
struct Piece {
    std::string_view text;
    uint32_t begin = 0;
    uint32_t end = 0;
    bool isComment = false;
    uint32_t token = 0; ///< Of a comment, the one after it.
};

class Formatter {
public:
    explicit Formatter(const SyntaxTree& tree)
        : tree(tree), text(tree.file->text()), roles(tree.source.tokens.size()), braces(roles.size()), partner(roles.size()),
          startsItem(roles.size()), startsLine(roles.size()), isElse(roles.size()), indents(roles.size()) {}

    std::string run() {
        for (const Node* item : tree.items) {
            startsItem[item->firstToken] = true;
            visit(item);
        }
        matchBrackets();
        collectPieces();
        chooseBraces();
        for (size_t i = 0; i < pieces.size(); ++i) {
            write(i);
        }
        endLine();
        alignComments();
        std::string result;
        for (const Line& each : lines) {
            result += each.code;
            if (!each.comment.empty()) {
                result += std::string(each.commentColumn - width(each.code), ' ');
                result += each.comment;
            }
            result += '\n';
        }
        return result;
    }

private:
    /// A line of the result, whose last comment is kept apart to line it up with others.
    struct Line {
        std::string code;
        std::string comment = {};
        size_t commentColumn = 0;
        size_t oldColumn = 0; ///< Of the comment, in the text as it was.
    };
    struct Open {
        uint32_t token = 0;
        size_t base = 0; ///< The indentation of what closes it.
    };

    const SyntaxTree& tree;
    std::string_view text;
    std::vector<Role> roles;
    std::vector<Brace> braces;
    std::vector<uint32_t> partner; ///< Of an opening bracket, what closes it.
    std::vector<bool> startsItem;  ///< Statements, declarations and what follows a comma.
    std::vector<bool> startsLine;  ///< Functions, which are never behind something else.
    std::vector<bool> isElse;      ///< The `else` of a statement.
    std::vector<size_t> indents;   ///< Of the line where each token went.
    std::vector<Piece> pieces;
    std::vector<Line> lines;
    std::vector<Open> open;
    std::string line;
    size_t indent = 0;
    bool isLineStart = true;
    bool hasOwnLineBraces = false;

    TokenKind kindOf(uint32_t token) const { return tree.source.tokens[token].kind; }

    // ------------------------------------------------------------ the tree

    void visit(const Node* node) {
        note(node);
        forEachChild(node, [this](const Node* child) { visit(child); });
    }

    void markOperator(const Node* left, const Node* right) {
        bool isFirst = true;
        for (uint32_t i = left->endToken; i < right->firstToken; ++i) {
            if (kindOf(i) != TokenKind::LeftParen && kindOf(i) != TokenKind::RightParen) {
                roles[i] = isFirst ? Role::Operator : Role::Rest;
                isFirst = false;
            }
        }
    }

    void markBrace(uint32_t token, BraceOwner owner, uint32_t statement, bool hasStatements = false) {
        braces[token] = {.isKnown = true, .owner = owner, .hasStatements = hasStatements, .statement = statement};
    }

    /// The first token of this kind from `token` on, before `end`, or `end`.
    uint32_t find(TokenKind kind, uint32_t token, uint32_t end) const {
        while (token < end && kindOf(token) != kind) {
            ++token;
        }
        return token;
    }

    void markLabel(const Name& label) {
        if (label) {
            roles[label.token + 1] = Role::Label;
        }
    }

    /// Marks the body of a statement.
    void markBody(const Node* statement, const Node* body) {
        if (const Block* block = as<Block>(body)) {
            markBrace(block->firstToken, BraceOwner::Statement, statement->firstToken, true);
        }
    }

    void markMembers(const Node* declaration, List<Node*> members) {
        // The members come last, so the brace is the last one before them.
        uint32_t brace = members.empty() ? declaration->endToken - 1 : members.front()->firstToken;
        while (brace > declaration->firstToken && kindOf(brace) != TokenKind::LeftBrace) {
            --brace;
        }
        if (kindOf(brace) == TokenKind::LeftBrace) {
            markBrace(brace, BraceOwner::Statement, declaration->firstToken);
        }
        for (const Node* member : members) {
            startsItem[member->firstToken] = true;
            startsLine[member->firstToken] = as<FunctionDecl>(member) != nullptr;
        }
    }

    void note(const Node* node) {
        if (const auto* binary = as<BinaryExpr>(node)) {
            markOperator(binary->left, binary->right);
        } else if (const auto* assign = as<AssignStmt>(node)) {
            markOperator(assign->target, assign->value);
        } else if (const auto* result = as<ResultType>(node)) {
            if (result->error != nullptr) {
                roles[find(TokenKind::Bang, result->error->endToken, result->value->firstToken)] = Role::Tight;
            }
        } else if (as<OptionalType>(node) != nullptr) {
            roles[node->firstToken] = Role::Prefix; // Also when it is `??`.
        } else if (as<SliceType>(node) != nullptr) {
            roles[node->firstToken + 1] = Role::Prefix;
        } else if (const auto* array = as<ArrayType>(node)) {
            roles[find(TokenKind::RightBracket, array->length->endToken, node->endToken)] = Role::Prefix;
        } else if (as<VariantExpr>(node) != nullptr) {
            roles[node->firstToken] = Role::Start;
        } else if (const auto* call = as<CallExpr>(node)) {
            roles[find(TokenKind::LeftParen, call->callee->endToken, call->endToken)] = Role::Tight;
        } else if (const auto* type = as<FunctionType>(node)) {
            roles[find(TokenKind::LeftParen, type->result->endToken, node->endToken)] = Role::Tight;
        } else if (const auto* made = as<InlineFunction>(node)) {
            roles[find(TokenKind::LeftParen, made->result->endToken, node->endToken)] = Role::Tight;
        } else if (const auto* assembly = as<AsmStmt>(node)) {
            roles[assembly->code - 1] = Role::Tight;
            for (const AsmOperand& operand : assembly->operands) {
                roles[operand.place - 1] = Role::Tight;
            }
        } else if (const auto* index = as<IndexExpr>(node)) {
            roles[find(TokenKind::LeftBracket, index->base->endToken, index->endToken)] = Role::Tight;
        } else if (const auto* slice = as<SliceExpr>(node)) {
            roles[find(TokenKind::LeftBracket, slice->base->endToken, slice->endToken)] = Role::Tight;
        } else if (const auto* literal = as<StructLiteral>(node)) {
            markBrace(find(TokenKind::LeftBrace, literal->type->endToken, node->endToken), BraceOwner::Expression, node->firstToken);
        } else if (const auto* choice = as<SwitchExpr>(node)) {
            markBrace(find(TokenKind::LeftBrace, choice->subject->endToken, node->endToken), BraceOwner::Expression, node->firstToken);
            uint32_t start = find(TokenKind::LeftBrace, choice->subject->endToken, node->endToken) + 1;
            for (const SwitchArm& arm : choice->arms) {
                startsItem[start] = true;
                start = arm.body->endToken;
                while (start + 1 < node->endToken && (kindOf(start) == TokenKind::RightParen || kindOf(start) == TokenKind::Comma)) {
                    ++start;
                }
                for (const Pattern& pattern : arm.patterns) {
                    if (pattern.kind == Pattern::Kind::Variant) {
                        roles[pattern.variant.token - 1] = Role::Start;
                    }
                }
            }
        } else if (const auto* block = as<Block>(node)) {
            if (!braces[block->firstToken].isKnown) {
                markBrace(block->firstToken, BraceOwner::Expression, block->firstToken, true);
            }
            for (const Node* statement : block->statements) {
                startsItem[statement->firstToken] = true;
            }
        } else if (const auto* branch = as<IfStmt>(node)) {
            markBody(node, branch->thenBody);
            markBody(node, branch->elseBody);
            if (branch->elseBody != nullptr) {
                isElse[find(TokenKind::Else, branch->thenBody->endToken, branch->elseBody->firstToken)] = true;
            }
        } else if (const auto* loop = as<WhileStmt>(node)) {
            markLabel(loop->label);
            markBody(node, loop->body);
        } else if (const auto* each = as<ForStmt>(node)) {
            markLabel(each->label);
            markBody(node, each->body);
        } else if (const auto* later = as<DeferStmt>(node)) {
            markBody(node, later->body);
        } else if (const auto* unsafe = as<UnsafeStmt>(node)) {
            markBody(node, unsafe->body);
        } else if (const auto* early = as<ComptimeStmt>(node)) {
            markBody(node, early->body);
        } else if (const auto* function = as<FunctionDecl>(node)) {
            markBody(node, function->body);
        } else if (const auto* test = as<TestDecl>(node)) {
            markBody(node, test->body);
        } else if (const auto* comptime = as<ComptimeDecl>(node)) {
            markBody(node, comptime->body);
        } else if (const auto* structure = as<StructDecl>(node)) {
            markMembers(node, structure->members);
        } else if (const auto* enumeration = as<EnumDecl>(node)) {
            markMembers(node, enumeration->members);
        } else if (const auto* interface = as<InterfaceDecl>(node)) {
            markMembers(node, interface->members);
        } else if (const auto* outside = as<ExternBlock>(node)) {
            markMembers(node, outside->members);
        } else if (const auto* unnamed = as<StructExpr>(node)) {
            markMembers(node, unnamed->members);
        }
    }

    // ------------------------------------------------------------ the text

    void matchBrackets() {
        std::vector<uint32_t> waiting;
        for (uint32_t i = 0; i < roles.size(); ++i) {
            const TokenKind kind = kindOf(i);
            if (kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket || kind == TokenKind::LeftBrace) {
                waiting.push_back(i);
                startsItem[i + 1] = true;
            } else if ((kind == TokenKind::RightParen || kind == TokenKind::RightBracket || kind == TokenKind::RightBrace) && !waiting.empty()) {
                partner[waiting.back()] = i;
                waiting.pop_back();
            } else if (kind == TokenKind::Comma) {
                startsItem[i + 1] = true;
            } else if (kind == TokenKind::EndOfFile) {
                return; // The expressions in strings come after this.
            }
        }
    }

    void collectPieces() {
        const auto& comments = tree.source.comments;
        size_t next = 0;
        for (uint32_t i = 0; i < roles.size(); ++i) {
            const Token& token = tree.source.tokens[i];
            const bool isEnd = token.kind == TokenKind::EndOfFile;
            for (; next < comments.size() && (isEnd || comments[next].begin < token.range.begin); ++next) {
                const SourceRange range = comments[next];
                pieces.push_back({text.substr(range.begin, range.end - range.begin), range.begin, range.end, true, i});
            }
            if (isEnd) {
                return;
            }
            pieces.push_back({text.substr(token.range.begin, token.range.end - token.range.begin), token.range.begin, token.range.end, false, i});
        }
    }

    size_t breaksBetween(uint32_t begin, uint32_t end) const {
        return static_cast<size_t>(std::ranges::count(text.substr(begin, end - begin), '\n'));
    }
    size_t breaksBefore(size_t piece) const {
        return piece == 0 ? 0 : breaksBetween(pieces[piece - 1].end, pieces[piece].begin);
    }

    /// Whether what is in these brackets takes more than one line.
    bool isBroken(uint32_t opening) const {
        const auto& tokens = tree.source.tokens;
        return breaksBetween(tokens[opening].range.end, tokens[partner[opening]].range.begin) != 0;
    }

    /// Finds out whether opening braces have their own lines in most places.
    void chooseBraces() {
        int own = 0;
        for (size_t i = 1; i < pieces.size(); ++i) {
            const uint32_t token = pieces[i].token;
            if (!pieces[i].isComment && kindOf(token) == TokenKind::LeftBrace && braces[token].isKnown && !startsItem[token] && isBroken(token)) {
                own += breaksBefore(i) != 0 ? 1 : -1;
            }
        }
        hasOwnLineBraces = own > 0;
    }

    /// How many lines end between the piece before this one and this one.
    size_t breaksFor(size_t i) const {
        if (i == 0) {
            return 0;
        }
        const Piece& last = pieces[i - 1];
        const Piece& piece = pieces[i];
        const size_t written = std::min<size_t>(breaksBefore(i), 2);
        if (last.isComment) {
            return last.text.starts_with("//") ? std::max<size_t>(written, 1) : written;
        }
        const TokenKind before = kindOf(last.token);
        const bool isAfterOpening = before == TokenKind::LeftBrace || before == TokenKind::LeftParen || before == TokenKind::LeftBracket;
        if (piece.isComment) {
            return isAfterOpening ? std::min<size_t>(written, 1) : written;
        }
        const TokenKind kind = kindOf(piece.token);
        if (kind == TokenKind::Comma || kind == TokenKind::Semicolon) {
            return 0;
        }
        if (kind == TokenKind::LeftBrace && braces[piece.token].isKnown && !startsItem[piece.token]) {
            return isBroken(piece.token) && hasOwnLineBraces ? 1 : 0;
        }
        if (isElse[piece.token] && before == TokenKind::RightBrace) {
            return !isBroken(opener(last.token)) ? std::min<size_t>(written, 1) : hasOwnLineBraces ? 1 : 0;
        }
        const bool isClosing = kind == TokenKind::RightBrace || kind == TokenKind::RightParen || kind == TokenKind::RightBracket;
        if (before == TokenKind::LeftBrace) {
            return isBroken(last.token) && (!isClosing || hasOwnLineBraces) ? 1 : 0;
        }
        if (kind == TokenKind::RightBrace) {
            return isBroken(opener(piece.token)) ? 1 : 0;
        }
        if (isAfterOpening || isClosing || !startsItem[piece.token]) {
            return std::min<size_t>(written, 1);
        }
        const bool isTopLevel = open.empty() && before != TokenKind::Comma;
        const bool isStatement = !open.empty() && braces[open.back().token].hasStatements && isBroken(open.back().token) && before != TokenKind::Comma;
        return isTopLevel || isStatement || (startsLine[piece.token] && isBroken(open.back().token)) ? std::max<size_t>(written, 1) : written;
    }

    /// The bracket that this one closes. It is always the last open one.
    uint32_t opener(uint32_t closing) const {
        if (!open.empty() && partner[open.back().token] == closing) {
            return open.back().token;
        }
        return static_cast<uint32_t>(std::ranges::find(partner, closing) - partner.begin());
    }

    // ------------------------------------------------------------ spaces

    bool hasSpace(const Piece& left, const Piece& right) const {
        if (left.isComment || right.isComment) {
            if (!left.isComment) {
                const TokenKind kind = kindOf(left.token);
                return kind != TokenKind::LeftParen && kind != TokenKind::LeftBracket;
            }
            const TokenKind kind = right.isComment ? TokenKind::Name : kindOf(right.token);
            return kind != TokenKind::Comma && kind != TokenKind::Semicolon && kind != TokenKind::RightParen && kind != TokenKind::RightBracket;
        }
        const TokenKind a = kindOf(left.token);
        const TokenKind b = kindOf(right.token);
        const Role roleA = roles[left.token];
        const Role roleB = roles[right.token];
        if (roleB == Role::Rest || roleB == Role::Label) {
            return false;
        }
        if (roleA == Role::Operator || roleA == Role::Rest || roleB == Role::Operator) {
            return true;
        }
        if (roleA == Role::Tight || roleB == Role::Tight || roleA == Role::Start || roleA == Role::Prefix) {
            return false;
        }
        switch (b) {
        case TokenKind::Comma:
        case TokenKind::Semicolon:
        case TokenKind::RightParen:
        case TokenKind::RightBracket:
        case TokenKind::Range:
        case TokenKind::RangeInclusive: return false;
        case TokenKind::Less:
        case TokenKind::Greater: return false; // Not an operator, so these are for generics.
        default: break;
        }
        switch (a) {
        case TokenKind::LeftParen:
        case TokenKind::LeftBracket:
        case TokenKind::Dot:
        case TokenKind::Range:
        case TokenKind::RangeInclusive:
        case TokenKind::Less:
        // The operators in front of a type or a value.
        case TokenKind::Star:
        case TokenKind::Question:
        case TokenKind::Bang:
        case TokenKind::Amp:
        case TokenKind::Minus:
        case TokenKind::WrapMinus:
        case TokenKind::Tilde: return false;
        default: break;
        }
        if (b == TokenKind::Dot && roleB != Role::Start) {
            return false;
        }
        if (a == TokenKind::LeftBrace && b == TokenKind::RightBrace) {
            return false;
        }
        if (b == TokenKind::LeftParen) {
            if (a == TokenKind::Attribute) {
                return left.end != right.begin; // `@escapes (T)` and `@align(16)` are not the same.
            }
            // Parameters follow a name or `List<T>`.
            return a != TokenKind::Name && a != TokenKind::Greater && a != TokenKind::RightBracket;
        }
        return true;
    }

    // ------------------------------------------------------------ lines

    static size_t width(std::string_view code) {
        return static_cast<size_t>(std::ranges::count_if(code, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
    }

    void endLine() {
        if (isLineStart) {
            return;
        }
        lines.push_back({.code = std::move(line)});
        line.clear();
        isLineStart = true;
    }

    /// Where a line begins that has this piece first.
    size_t indentFor(const Piece& piece) const {
        const TokenKind kind = kindOf(piece.token);
        const bool isClosing = !piece.isComment && !open.empty() && partner[open.back().token] == piece.token;
        const size_t base = open.empty() ? 0 : open.back().base;
        if (isClosing) {
            return base;
        }
        const size_t inside = open.empty() ? 0 : base + step;
        if (piece.isComment || startsItem[piece.token] || isElse[piece.token]) {
            return inside;
        }
        if (kind == TokenKind::LeftBrace && braces[piece.token].isKnown) {
            const Brace& brace = braces[piece.token];
            return brace.owner == BraceOwner::Statement ? indents[brace.statement] : indent;
        }
        const bool isGroup = !open.empty() && kindOf(open.back().token) != TokenKind::LeftBrace && !hasCommas(open.back().token);
        return isGroup ? inside : inside + step;
    }

    /// Whether there is a list in these brackets.
    bool hasCommas(uint32_t opening) const {
        int depth = 0;
        for (uint32_t i = opening + 1; i < partner[opening]; ++i) {
            const TokenKind kind = kindOf(i);
            if (kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket || kind == TokenKind::LeftBrace) {
                ++depth;
            } else if (kind == TokenKind::RightParen || kind == TokenKind::RightBracket || kind == TokenKind::RightBrace) {
                --depth;
            } else if (kind == TokenKind::Comma && depth == 0) {
                return true;
            }
        }
        return false;
    }

    size_t oldColumn(uint32_t position) const {
        const size_t start = text.rfind('\n', position == 0 ? 0 : position - 1);
        return width(text.substr(start == std::string_view::npos ? 0 : start + 1, position - (start == std::string_view::npos ? 0 : start + 1)));
    }

    /// Adds a comment whose further lines move along with the first.
    void writeComment(const Piece& piece) {
        const size_t old = oldColumn(piece.begin);
        const size_t now = width(line);
        std::string_view rest = piece.text;
        for (bool isFirst = true; !rest.empty() || isFirst; isFirst = false) {
            const size_t end = rest.find('\n');
            std::string_view part = rest.substr(0, end);
            rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
            part = part.substr(0, part.find_last_not_of(" \t\r") + 1);
            if (isFirst) {
                line += part;
                continue;
            }
            lines.push_back({.code = std::move(line)});
            line.clear();
            const size_t spaces = std::min(part.find_first_not_of(" \t"), part.size());
            part.remove_prefix(spaces);
            if (!part.empty()) {
                line = std::string(spaces + now > old ? spaces + now - old : 0, ' ');
                line += part;
            }
        }
    }

    void write(size_t i) {
        const Piece& piece = pieces[i];
        const size_t breaks = breaksFor(i);
        const size_t lineIndent = indent;
        if (breaks != 0) {
            endLine();
            if (breaks > 1) {
                lines.push_back({});
            }
        }
        if (isLineStart) {
            indent = indentFor(piece);
            line = std::string(indent, ' ');
        } else if (piece.isComment && piece.text.starts_with("//")) {
            lines.push_back({.code = std::move(line), .comment = std::string(piece.text.substr(0, piece.text.find_last_not_of(" \t\r") + 1)),
                             .oldColumn = oldColumn(piece.begin)});
            line.clear();
            isLineStart = true;
            return;
        } else if (hasSpace(pieces[i - 1], piece)) {
            line += ' ';
        }
        isLineStart = false;
        if (piece.isComment) {
            writeComment(piece);
            return;
        }
        line += piece.text;
        indents[piece.token] = indent;
        const TokenKind kind = kindOf(piece.token);
        if (kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket || kind == TokenKind::LeftBrace) {
            const Brace& brace = braces[piece.token];
            const bool isOfStatement = brace.isKnown && brace.owner == BraceOwner::Statement;
            open.push_back({piece.token, isOfStatement ? indents[brace.statement] : breaks != 0 && brace.isKnown ? lineIndent : indent});
        } else if (!open.empty() && partner[open.back().token] == piece.token) {
            open.pop_back();
        }
    }

    /// Lines up the comments at the ends of lines that follow each other, if they were
    /// lined up before.
    void alignComments() {
        for (size_t i = 0; i < lines.size();) {
            size_t end = i;
            size_t widest = 0;
            while (end < lines.size() && !lines[end].comment.empty() && lines[end].oldColumn == lines[i].oldColumn) {
                widest = std::max(widest, width(lines[end].code));
                ++end;
            }
            for (size_t j = i; j < end; ++j) {
                lines[j].commentColumn = widest + 1;
            }
            i = std::max(end, i + 1);
        }
    }
};

} // namespace

std::string format(const SyntaxTree& tree) { return Formatter(tree).run(); }

} // namespace crucio
