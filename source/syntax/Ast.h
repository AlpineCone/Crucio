#pragma once

#include "syntax/Token.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace crucio {

// The syntax tree. Every node knows which tokens it covers, so tools can get
// from the tree back to the exact text. Pointers to children are never null
// unless a comment says so; missing code is an ErrorNode.

#define CRUCIO_NODES(X)                                                                            \
    X(ErrorNode)                                                                                   \
    /* types */                                                                                    \
    X(NamedType) X(PointerType) X(SliceType) X(ArrayType) X(OptionalType) X(ResultType)            \
    X(FunctionType)                                                                                \
    /* expressions */                                                                              \
    X(NameExpr) X(SelfExpr) X(LiteralExpr) X(VariantExpr) X(MemberExpr) X(IndexExpr)               \
    X(SliceExpr) X(CallExpr) X(UnaryExpr) X(BinaryExpr) X(CatchExpr) X(IfExpr) X(SwitchExpr)       \
    X(ArrayLiteral) X(ArrayFill) X(StructLiteral) X(InlineFunction) X(StructExpr) X(JumpExpr)      \
    /* statements */                                                                               \
    X(Block) X(LocalStmt) X(AssignStmt) X(CallStmt) X(IfStmt) X(WhileStmt) X(ForStmt)              \
    X(DeferStmt) X(UnsafeStmt) X(ComptimeStmt) X(AsmStmt)                                          \
    /* declarations */                                                                             \
    X(ImportDecl) X(HeaderImportDecl) X(FunctionDecl) X(StructDecl) X(EnumDecl) X(UnionDecl)       \
    X(InterfaceDecl) X(AliasDecl) X(GlobalDecl) X(FieldDecl) X(VariantDecl) X(TestDecl)            \
    X(ExternBlock) X(ComptimeDecl)

enum class NodeKind : uint8_t {
#define X(name) name,
    CRUCIO_NODES(X)
#undef X
};

std::string_view nodeName(NodeKind kind);

template <typename T>
using List = std::span<T>;

struct Node {
    NodeKind kind;
    /// Indexes of the first token and the one after the last.
    uint32_t firstToken = 0;
    uint32_t endToken = 0;

protected:
    explicit Node(NodeKind kind) : kind(kind) {}
};

template <NodeKind K>
struct NodeOf : Node {
    static constexpr NodeKind nodeKind = K;
    NodeOf() : Node(K) {}
};

template <typename T>
const T* as(const Node* node) {
    return node != nullptr && node->kind == T::nodeKind ? static_cast<const T*>(node) : nullptr;
}

struct Name {
    std::string_view text;
    uint32_t token = 0;
    explicit operator bool() const { return !text.empty(); }
};

struct ErrorNode : NodeOf<NodeKind::ErrorNode> {};

// ---- types

/// `std.List<int32>`. Arguments are types, literals or names of constants.
struct NamedType : NodeOf<NodeKind::NamedType> {
    List<Name> path;
    List<Node*> arguments;
};
struct PointerType : NodeOf<NodeKind::PointerType> {
    bool isMutable = false;
    Node* target = nullptr;
};
struct SliceType : NodeOf<NodeKind::SliceType> {
    bool isMutable = false;
    Node* element = nullptr;
};
struct ArrayType : NodeOf<NodeKind::ArrayType> {
    Node* length = nullptr;
    Node* element = nullptr;
};
struct OptionalType : NodeOf<NodeKind::OptionalType> {
    Node* value = nullptr;
};
struct ResultType : NodeOf<NodeKind::ResultType> {
    Node* error = nullptr; ///< Null in `!T`.
    Node* value = nullptr;
};
struct FunctionType : NodeOf<NodeKind::FunctionType> {
    Node* result = nullptr;
    List<Node*> parameters;
    bool isCapturing = false;
};

// ---- expressions

struct NameExpr : NodeOf<NodeKind::NameExpr> {
    Name name;
    List<Node*> arguments; ///< Generic arguments.
};
struct SelfExpr : NodeOf<NodeKind::SelfExpr> {};
struct LiteralExpr : NodeOf<NodeKind::LiteralExpr> {
    TokenKind literal = TokenKind::Null;
};
/// `.Red`
struct VariantExpr : NodeOf<NodeKind::VariantExpr> {
    Name name;
};
struct MemberExpr : NodeOf<NodeKind::MemberExpr> {
    Node* base = nullptr;
    Name name;
    List<Node*> arguments; ///< Generic arguments.
};
struct IndexExpr : NodeOf<NodeKind::IndexExpr> {
    Node* base = nullptr;
    Node* index = nullptr;
};
struct SliceExpr : NodeOf<NodeKind::SliceExpr> {
    Node* base = nullptr;
    Node* low = nullptr;  ///< May be null.
    Node* high = nullptr; ///< May be null.
};
struct CallExpr : NodeOf<NodeKind::CallExpr> {
    Node* callee = nullptr;
    List<Node*> arguments;
};

enum class UnaryOperator : uint8_t {
    Negate, Not, Complement, Dereference, Address, MutableAddress, Try, Comptime, Unsafe,
};
std::string_view spelling(UnaryOperator op);

struct UnaryExpr : NodeOf<NodeKind::UnaryExpr> {
    UnaryOperator op = UnaryOperator::Negate;
    Node* operand = nullptr;
};

enum class BinaryOperator : uint8_t {
    Coalesce, Or, And, Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual, BitOr, BitXor,
    BitAnd, ShiftLeft, ShiftRight, Add, Subtract, WrapAdd, WrapSubtract, Multiply, Divide,
    Remainder, WrapMultiply,
};
std::string_view spelling(BinaryOperator op);

struct BinaryExpr : NodeOf<NodeKind::BinaryExpr> {
    BinaryOperator op = BinaryOperator::Add;
    Node* left = nullptr;
    Node* right = nullptr;
};
struct CatchExpr : NodeOf<NodeKind::CatchExpr> {
    Node* value = nullptr;
    Name error;
    Node* fallback = nullptr; ///< A Block or an expression.
};
struct IfExpr : NodeOf<NodeKind::IfExpr> {
    Node* condition = nullptr;
    Node* thenValue = nullptr;
    Node* elseValue = nullptr;
};

enum class BindingKind : uint8_t { Value, Pointer, MutablePointer };
struct Binding {
    BindingKind kind = BindingKind::Value;
    Name name;
};
struct Pattern {
    enum class Kind : uint8_t { Else, Variant, Constant, Range };
    Kind kind = Kind::Else;
    Name variant;
    List<Binding> bindings;
    Node* low = nullptr;  ///< The constant, or the start of the range.
    Node* high = nullptr; ///< Only for Range.
};
struct SwitchArm {
    List<Pattern> patterns;
    Node* body = nullptr; ///< A Block, a JumpExpr or another expression.
};
/// A `switch`, whether it is a statement or gives a value.
struct SwitchExpr : NodeOf<NodeKind::SwitchExpr> {
    Node* subject = nullptr;
    List<SwitchArm> arms;
};
struct ArrayLiteral : NodeOf<NodeKind::ArrayLiteral> {
    List<Node*> elements;
};
/// `[value; count]`
struct ArrayFill : NodeOf<NodeKind::ArrayFill> {
    Node* value = nullptr;
    Node* count = nullptr;
};
struct FieldValue {
    Name name;
    Node* value = nullptr;
};
struct StructLiteral : NodeOf<NodeKind::StructLiteral> {
    Node* type = nullptr;
    List<FieldValue> fields;
};

struct Parameter {
    enum class Kind : uint8_t { Normal, Self, SelfPointer, SelfMutablePointer, Variadic };
    Kind kind = Kind::Normal;
    List<Name> attributes;
    Node* type = nullptr; ///< Null for self and `...`.
    Name name;            ///< Empty for `...`.
    Node* defaultValue = nullptr; ///< May be null.
};
struct Block : NodeOf<NodeKind::Block> {
    List<Node*> statements;
};
struct InlineFunction : NodeOf<NodeKind::InlineFunction> {
    Node* result = nullptr;
    List<Parameter> parameters;
    Block* body = nullptr;
};
/// `struct { ... }` as a value, for building types at compile time.
struct StructExpr : NodeOf<NodeKind::StructExpr> {
    List<Node*> members;
};

enum class JumpKind : uint8_t { Return, Fail, Break, Continue };
/// `return`, `fail`, `break` and `continue`, as a statement or after `??` and
/// `=>`.
struct JumpExpr : NodeOf<NodeKind::JumpExpr> {
    JumpKind jump = JumpKind::Return;
    Node* value = nullptr; ///< May be null, and always is for break and continue.
    Name label;            ///< May be empty.
};

// ---- statements

struct LocalStmt : NodeOf<NodeKind::LocalStmt> {
    bool isMutable = false;
    Node* type = nullptr; ///< Null when inferred.
    Name name;
    Node* value = nullptr;
};
struct AssignStmt : NodeOf<NodeKind::AssignStmt> {
    Node* target = nullptr;
    bool isCompound = false;
    BinaryOperator op = BinaryOperator::Add; ///< Only when compound.
    Node* value = nullptr;
};
/// A call used as a statement, with any `try`, `unsafe` or `catch` around it.
struct CallStmt : NodeOf<NodeKind::CallStmt> {
    Node* call = nullptr;
};
struct IfStmt : NodeOf<NodeKind::IfStmt> {
    Node* condition = nullptr;
    Block* thenBody = nullptr;
    Node* elseBody = nullptr; ///< Null, a Block or an IfStmt.
};
struct WhileStmt : NodeOf<NodeKind::WhileStmt> {
    Name label;
    Node* condition = nullptr;
    Block* body = nullptr;
};
struct ForStmt : NodeOf<NodeKind::ForStmt> {
    Name label;
    Name index; ///< May be empty.
    Binding item;
    Node* sequence = nullptr; ///< The start when this is a range.
    bool isRange = false;
    bool isInclusive = false;
    Node* rangeEnd = nullptr;
    Block* body = nullptr;
};
struct DeferStmt : NodeOf<NodeKind::DeferStmt> {
    bool onErrorOnly = false;
    Node* body = nullptr;
};
struct UnsafeStmt : NodeOf<NodeKind::UnsafeStmt> {
    Node* body = nullptr; ///< A Block or an AsmStmt.
};
/// `comptime` before a block, an `if`, a loop or a local variable.
struct ComptimeStmt : NodeOf<NodeKind::ComptimeStmt> {
    Node* body = nullptr;
};
struct AsmOperand {
    enum class Kind : uint8_t { In, Out, InOut, Clobber };
    Kind kind = Kind::In;
    uint32_t place = 0; ///< The string token.
    Node* value = nullptr; ///< Null for Clobber.
};
struct AsmStmt : NodeOf<NodeKind::AsmStmt> {
    uint32_t code = 0; ///< The string token.
    List<AsmOperand> operands;
};

// ---- declarations

struct Attribute {
    Name name;
    List<Node*> arguments;
};
/// What may stand in front of any declaration.
struct Modifiers {
    List<Attribute> attributes;
    bool isPublic = false;
};
struct GenericParameter {
    Name name;
    Node* type = nullptr; ///< Set when the argument is a value.
    List<Node*> bounds;   ///< Interfaces, when the argument is a type.
};

struct ImportDecl : NodeOf<NodeKind::ImportDecl> {
    Modifiers modifiers;
    List<Name> path;
    Name alias; ///< May be empty.
};
struct HeaderImportDecl : NodeOf<NodeKind::HeaderImportDecl> {
    Modifiers modifiers;
    uint32_t header = 0; ///< The string token.
    Name alias;
};
struct FunctionDecl : NodeOf<NodeKind::FunctionDecl> {
    Modifiers modifiers;
    uint32_t externToken = 0; ///< The string after `extern`, or 0.
    bool isUnsafe = false;
    Node* result = nullptr;
    Name name;
    List<GenericParameter> generics;
    List<Parameter> parameters;
    Block* body = nullptr; ///< Null for a declaration without a body.
};
struct StructDecl : NodeOf<NodeKind::StructDecl> {
    Modifiers modifiers;
    bool isResource = false;
    Name name;
    List<GenericParameter> generics;
    List<Node*> bases;
    List<Node*> members;
};
struct EnumDecl : NodeOf<NodeKind::EnumDecl> {
    Modifiers modifiers;
    bool isResource = false;
    Name name;
    List<GenericParameter> generics;
    List<Node*> bases;
    List<Node*> members; ///< VariantDecls, then FunctionDecls.
};
struct UnionDecl : NodeOf<NodeKind::UnionDecl> {
    Modifiers modifiers;
    Name name;
    List<GenericParameter> generics;
    List<Node*> members;
};
struct InterfaceDecl : NodeOf<NodeKind::InterfaceDecl> {
    Modifiers modifiers;
    Name name;
    List<GenericParameter> generics;
    List<Node*> bases;
    List<Node*> members; ///< FunctionDecls without a body.
};
struct AliasDecl : NodeOf<NodeKind::AliasDecl> {
    Modifiers modifiers;
    Name name;
    List<GenericParameter> generics;
    bool isComputed = false; ///< The target is a call, after `comptime`.
    Node* target = nullptr;
};
struct GlobalDecl : NodeOf<NodeKind::GlobalDecl> {
    Modifiers modifiers;
    bool isMutable = false;
    Node* type = nullptr; ///< Null when inferred.
    Name name;
    Node* value = nullptr;
};
struct FieldDecl : NodeOf<NodeKind::FieldDecl> {
    Modifiers modifiers;
    Node* type = nullptr;
    Name name;
    Node* defaultValue = nullptr; ///< May be null.
};
struct VariantDecl : NodeOf<NodeKind::VariantDecl> {
    Name name;
    List<Parameter> payload;
    Node* value = nullptr; ///< May be null.
};
struct TestDecl : NodeOf<NodeKind::TestDecl> {
    uint32_t name = 0; ///< The string token.
    Block* body = nullptr;
};
struct ExternBlock : NodeOf<NodeKind::ExternBlock> {
    uint32_t language = 0; ///< The string token.
    List<Node*> members;
};
struct ComptimeDecl : NodeOf<NodeKind::ComptimeDecl> {
    Block* body = nullptr;
};

} // namespace crucio
