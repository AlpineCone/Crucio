#include "syntax/Parser.h"

#include <format>
#include <utility>

namespace crucio {

std::string_view nodeName(NodeKind kind) {
    switch (kind) {
#define X(name) case NodeKind::name: return #name;
        CRUCIO_NODES(X)
#undef X
    }
    std::unreachable();
}

std::string_view spelling(UnaryOperator op) {
    using enum UnaryOperator;
    switch (op) {
    case Negate: return "-";
    case Not: return "!";
    case Complement: return "~";
    case Dereference: return "*";
    case Address: return "&";
    case MutableAddress: return "&var";
    case Try: return "try";
    case Comptime: return "comptime";
    case Unsafe: return "unsafe";
    }
    std::unreachable();
}

std::string_view spelling(BinaryOperator op) {
    using enum BinaryOperator;
    switch (op) {
    case Coalesce: return "??";
    case Or: return "||";
    case And: return "&&";
    case Equal: return "==";
    case NotEqual: return "!=";
    case Less: return "<";
    case LessEqual: return "<=";
    case Greater: return ">";
    case GreaterEqual: return ">=";
    case BitOr: return "|";
    case BitXor: return "^";
    case BitAnd: return "&";
    case ShiftLeft: return "<<";
    case ShiftRight: return ">>";
    case Add: return "+";
    case Subtract: return "-";
    case WrapAdd: return "+%";
    case WrapSubtract: return "-%";
    case Multiply: return "*";
    case Divide: return "/";
    case Remainder: return "%";
    case WrapMultiply: return "*%";
    }
    std::unreachable();
}

namespace {

/// Writes the tree as nested lists: `(kind part part ...)`. Words such as
/// `var` appear only when they apply, and types are written as in the source.
class Dumper {
public:
    explicit Dumper(const SyntaxTree& tree) : tree(tree) {}

    std::string run() {
        for (const Node* item : tree.items) {
            node(item);
            out += '\n';
        }
        return std::move(out);
    }

private:
    const SyntaxTree& tree;
    std::string out;

    std::string_view token(uint32_t index) const {
        return tree.file->text(tree.source.tokens[index].range);
    }

    void word(std::string_view text) {
        if (!out.empty() && out.back() != '(' && out.back() != '\n' && out.back() != '[') {
            out += ' ';
        }
        out += text;
    }
    void flag(bool set, std::string_view text) {
        if (set) {
            word(text);
        }
    }
    void open(std::string_view kind) { word("("); out += kind; }
    void close() { out += ')'; }
    void optional(const Node* child) {
        if (child != nullptr) {
            node(child);
        }
    }
    template <typename T>
    void nodes(List<T*> children) {
        for (const Node* child : children) {
            node(child);
        }
    }
    void group(std::string_view kind, List<Node*> children) {
        if (!children.empty()) {
            open(kind);
            nodes(children);
            close();
        }
    }
    void path(List<Name> names) {
        std::string text;
        for (const Name& name : names) {
            text += (text.empty() ? "" : ".");
            text += name.text;
        }
        word(text);
    }
    void binding(const Binding& item) {
        const char* prefix = item.kind == BindingKind::Value     ? ""
                             : item.kind == BindingKind::Pointer ? "*"
                                                                 : "*var ";
        word(std::format("{}{}", prefix, item.name.text));
    }

    void modifiers(const Modifiers& value) {
        for (const Attribute& attribute : value.attributes) {
            if (attribute.arguments.empty()) {
                word(attribute.name.text);
            } else {
                open(attribute.name.text);
                nodes(attribute.arguments);
                close();
            }
        }
        flag(value.isPublic, "pub");
    }
    void generics(List<GenericParameter> values) {
        for (const GenericParameter& value : values) {
            open("generic");
            optional(value.type);
            word(value.name.text);
            nodes(value.bounds);
            close();
        }
    }
    void parameters(List<Parameter> values) {
        open("parameters");
        for (const Parameter& value : values) {
            using enum Parameter::Kind;
            switch (value.kind) {
            case Self: word("self"); continue;
            case SelfPointer: word("*self"); continue;
            case SelfMutablePointer: word("*var self"); continue;
            case Variadic: word("..."); continue;
            case Normal: break;
            }
            open("parameter");
            for (const Name& attribute : value.attributes) {
                word(attribute.text);
            }
            node(value.type);
            word(value.name.text);
            optional(value.defaultValue);
            close();
        }
        close();
    }

    void node(const Node* any) {
        if (any->kind == NodeKind::ErrorNode) {
            word("<error>");
            return;
        }
        switch (any->kind) {
#define X(name) case NodeKind::name: visit(*static_cast<const name*>(any)); break;
            CRUCIO_NODES(X)
#undef X
        }
    }

    void visit(const ErrorNode&) {}

    void visit(const NamedType& n) {
        if (n.arguments.empty()) {
            path(n.path);
            return;
        }
        open("type");
        path(n.path);
        nodes(n.arguments);
        close();
    }
    void visit(const PointerType& n) { wrap(n.isMutable ? "*var" : "*", n.target); }
    void visit(const SliceType& n) { wrap(n.isMutable ? "[]var" : "[]", n.element); }
    void visit(const ArrayType& n) { pair("array", n.length, n.element); }
    void visit(const OptionalType& n) { wrap("?", n.value); }
    void visit(const ResultType& n) {
        open("!");
        optional(n.error);
        node(n.value);
        close();
    }
    void visit(const FunctionType& n) {
        open(n.isCapturing ? "capturing" : "function");
        node(n.result);
        nodes(n.parameters);
        close();
    }
    void wrap(std::string_view kind, const Node* child) {
        open(kind);
        node(child);
        close();
    }
    void pair(std::string_view kind, const Node* left, const Node* right) {
        open(kind);
        node(left);
        node(right);
        close();
    }

    void visit(const NameExpr& n) {
        if (n.arguments.empty()) {
            word(n.name.text);
            return;
        }
        open("generic");
        word(n.name.text);
        nodes(n.arguments);
        close();
    }
    void visit(const SelfExpr&) { word("self"); }
    void visit(const LiteralExpr& n) { word(token(n.firstToken)); }
    void visit(const VariantExpr& n) { word(std::format(".{}", n.name.text)); }
    void visit(const MemberExpr& n) {
        open("member");
        node(n.base);
        word(n.name.text);
        nodes(n.arguments);
        close();
    }
    void visit(const IndexExpr& n) { pair("index", n.base, n.index); }
    void visit(const SliceExpr& n) {
        open("slice");
        node(n.base);
        n.low != nullptr ? node(n.low) : word("..");
        n.high != nullptr ? node(n.high) : word("..");
        close();
    }
    void visit(const CallExpr& n) {
        open("call");
        node(n.callee);
        nodes(n.arguments);
        close();
    }
    void visit(const UnaryExpr& n) { wrap(spelling(n.op), n.operand); }
    void visit(const BinaryExpr& n) { pair(spelling(n.op), n.left, n.right); }
    void visit(const CatchExpr& n) {
        open("catch");
        node(n.value);
        word(n.error.text);
        node(n.fallback);
        close();
    }
    void visit(const IfExpr& n) {
        open("if");
        node(n.condition);
        node(n.thenValue);
        node(n.elseValue);
        close();
    }
    void visit(const SwitchExpr& n) {
        open("switch");
        node(n.subject);
        for (const SwitchArm& arm : n.arms) {
            open("case");
            for (const Pattern& pattern : arm.patterns) {
                visit(pattern);
            }
            word("=>");
            node(arm.body);
            close();
        }
        close();
    }
    void visit(const Pattern& pattern) {
        switch (pattern.kind) {
        case Pattern::Kind::Else: word("else"); break;
        case Pattern::Kind::Constant: node(pattern.low); break;
        case Pattern::Kind::Range: pair("..=", pattern.low, pattern.high); break;
        case Pattern::Kind::Variant:
            if (pattern.bindings.empty()) {
                word(std::format(".{}", pattern.variant.text));
                break;
            }
            open(std::format(".{}", pattern.variant.text));
            for (const Binding& item : pattern.bindings) {
                binding(item);
            }
            close();
        }
    }
    void visit(const ArrayLiteral& n) {
        open("elements");
        nodes(n.elements);
        close();
    }
    void visit(const ArrayFill& n) { pair("fill", n.value, n.count); }
    void visit(const StructLiteral& n) {
        open("new");
        node(n.type);
        for (const FieldValue& field : n.fields) {
            wrap(field.name.text, field.value);
        }
        close();
    }
    void visit(const InlineFunction& n) {
        open("inline");
        node(n.result);
        parameters(n.parameters);
        node(n.body);
        close();
    }
    void visit(const StructExpr& n) {
        open("struct");
        nodes(n.members);
        close();
    }
    void visit(const JumpExpr& n) {
        constexpr std::string_view names[] = {"return", "fail", "break", "continue"};
        open(names[static_cast<size_t>(n.jump)]);
        optional(n.value);
        flag(static_cast<bool>(n.label), n.label.text);
        close();
    }

    void visit(const Block& n) {
        open("block");
        nodes(n.statements);
        close();
    }
    void visit(const LocalStmt& n) { variable("local", n); }
    template <typename T>
    void variable(std::string_view kind, const T& n) {
        open(kind);
        if constexpr (requires { n.modifiers; }) {
            modifiers(n.modifiers);
        }
        flag(n.isMutable, "var");
        optional(n.type);
        word(n.name.text);
        node(n.value);
        close();
    }
    void visit(const AssignStmt& n) {
        pair(n.isCompound ? std::format("{}=", spelling(n.op)) : "=", n.target, n.value);
    }
    void visit(const CallStmt& n) { node(n.call); }
    void visit(const IfStmt& n) {
        open("if");
        node(n.condition);
        node(n.thenBody);
        optional(n.elseBody);
        close();
    }
    void visit(const WhileStmt& n) {
        open("while");
        flag(static_cast<bool>(n.label), std::format("{}:", n.label.text));
        node(n.condition);
        node(n.body);
        close();
    }
    void visit(const ForStmt& n) {
        open("for");
        flag(static_cast<bool>(n.label), std::format("{}:", n.label.text));
        flag(static_cast<bool>(n.index), std::format("{},", n.index.text));
        binding(n.item);
        if (n.isRange) {
            pair(n.isInclusive ? "..=" : "..", n.sequence, n.rangeEnd);
        } else {
            node(n.sequence);
        }
        node(n.body);
        close();
    }
    void visit(const DeferStmt& n) { wrap(n.onErrorOnly ? "errdefer" : "defer", n.body); }
    void visit(const UnsafeStmt& n) { wrap("unsafe", n.body); }
    void visit(const ComptimeStmt& n) { wrap("comptime", n.body); }
    void visit(const AsmStmt& n) {
        constexpr std::string_view names[] = {"in", "out", "inout", "clobber"};
        open("asm");
        word(token(n.code));
        for (const AsmOperand& operand : n.operands) {
            open(names[static_cast<size_t>(operand.kind)]);
            word(token(operand.place));
            optional(operand.value);
            close();
        }
        close();
    }

    void visit(const ImportDecl& n) {
        open("import");
        modifiers(n.modifiers);
        path(n.path);
        flag(static_cast<bool>(n.alias), n.alias.text);
        close();
    }
    void visit(const HeaderImportDecl& n) {
        open("import-c");
        modifiers(n.modifiers);
        word(token(n.header));
        word(n.alias.text);
        close();
    }
    void visit(const FunctionDecl& n) {
        open("function");
        modifiers(n.modifiers);
        flag(n.externToken != 0, std::format("extern {}", token(n.externToken)));
        flag(n.isUnsafe, "unsafe");
        node(n.result);
        word(n.name.text);
        generics(n.generics);
        parameters(n.parameters);
        optional(n.body);
        close();
    }
    void visit(const StructDecl& n) { typeDeclaration("struct", n); }
    void visit(const EnumDecl& n) { typeDeclaration("enum", n); }
    void visit(const UnionDecl& n) { typeDeclaration("union", n); }
    void visit(const InterfaceDecl& n) { typeDeclaration("interface", n); }
    template <typename T>
    void typeDeclaration(std::string_view kind, const T& n) {
        open(kind);
        modifiers(n.modifiers);
        if constexpr (requires { n.isResource; }) {
            flag(n.isResource, "resource");
        }
        word(n.name.text);
        generics(n.generics);
        if constexpr (requires { n.bases; }) {
            group("bases", n.bases);
        }
        nodes(n.members);
        close();
    }
    void visit(const AliasDecl& n) {
        open("alias");
        modifiers(n.modifiers);
        word(n.name.text);
        generics(n.generics);
        flag(n.isComputed, "comptime");
        node(n.target);
        close();
    }
    void visit(const GlobalDecl& n) { variable("global", n); }
    void visit(const FieldDecl& n) {
        open("field");
        modifiers(n.modifiers);
        node(n.type);
        word(n.name.text);
        optional(n.defaultValue);
        close();
    }
    void visit(const VariantDecl& n) {
        open("variant");
        word(n.name.text);
        if (!n.payload.empty()) {
            parameters(n.payload);
        }
        optional(n.value);
        close();
    }
    void visit(const TestDecl& n) {
        open("test");
        word(token(n.name));
        node(n.body);
        close();
    }
    void visit(const ExternBlock& n) {
        open("extern");
        word(token(n.language));
        nodes(n.members);
        close();
    }
    void visit(const ComptimeDecl& n) { wrap("comptime", n.body); }
};

} // namespace

std::string dump(const SyntaxTree& tree) {
    return Dumper(tree).run();
}

} // namespace crucio
