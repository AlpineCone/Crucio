#pragma once

#include "semantic/Types.h"
#include "syntax/Ast.h"

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APSInt.h>

#include <deque>
#include <string>

namespace crucio {

// The checked form of a program. Names are resolved, every expression has its
// final type, and every conversion and address is written out. Code generation
// relies on that and reports no errors in the program.

struct Function;
struct Stmt;

struct Local {
    std::string_view name;
    const Type* type = nullptr;
    bool isMutable = false;
};

struct Expr;

struct Global {
    std::string_view name;
    const Type* type = nullptr;
    bool isMutable = false;
    Expr* value = nullptr; ///< A constant.
};

struct Field {
    std::string_view name;
    const Type* type = nullptr;
    Expr* defaultValue = nullptr; ///< May be null.
};

struct StructInfo {
    std::string_view name;
    const StructDecl* declaration = nullptr;
    const Type* type = nullptr;
    List<Field> fields;
    std::map<std::string_view, Function*> methods;
    enum class State : uint8_t { New, Busy, Done } state = State::New;
    State defaults = State::New; ///< Whether `defaultValue` of the fields is ready.
};

enum class ExprKind : uint8_t {
    Error,
    // Constants
    Integer,  ///< `integer`. Also Bool and Character.
    Float,    ///< `real`
    Null,     ///< An absent optional.
    String,   ///< `text`, as a slice, or as a pointer for C.
    // Places: things that have an address
    Local,    ///< `local`
    Global,   ///< `global`
    Dereference, ///< *a
    Field,    ///< a.fields[index]
    Element,  ///< a[b], where a is an array place
    SliceElement, ///< a[b], where a is a slice
    // Values
    Function, ///< `function`
    Address,  ///< &a
    SliceOf,  ///< a[b..c], where a is a slice. b and c may be null.
    ArraySlice, ///< The array place a as a slice.
    Length,   ///< The length of slice a.
    Data,     ///< The pointer of slice a.
    Unary,    ///< `unary` a. Only Negate, Not and Complement.
    Binary,   ///< a `binary` b, on operands of one type. Shifts may differ.
    And,      ///< a && b
    Or,       ///< a || b
    Convert,  ///< a, changed as `conversion` says
    Call,     ///< a(items...)
    Struct,   ///< items, one for each field. They run in the order of their ranges.
    Array,    ///< items, one for each element
    Fill,     ///< a, repeated for every element
    Coalesce, ///< a ?? b
    If,       ///< if (a) b else c
    Jump,     ///< `jump`, which never finishes
    Never,    ///< a, which never finishes, where a value of another type is wanted
    Offset,   ///< Pointer a, moved by b elements
    MakeSlice, ///< Pointer a and length b
};

enum class Conversion : uint8_t {
    Widen,     ///< Number to a wider number that holds every value.
    Cast,      ///< Checked conversion between numbers and characters.
    Truncate,  ///< Keeps the low bits.
    Wrap,      ///< T to ?T.
    Unwrap,    ///< ?T to T where the checker has proved that it is not null.
    Reinterpret, ///< The same bits as another scalar of the same size.
    Relax,     ///< The same bits: *var T to *T, or []var T to []T.
};

struct Expr {
    ExprKind kind = ExprKind::Error;
    const Type* type = nullptr;
    SourceRange range;
    Expr* a = nullptr;
    Expr* b = nullptr;
    Expr* c = nullptr;
    List<Expr*> items;
    union {
        const llvm::APSInt* integer = nullptr;
        const llvm::APFloat* real;
        Local* local;
        Global* global;
        Function* function;
        Stmt* jump;
        uint64_t index;
    };
    std::string_view text;
    UnaryOperator unary = UnaryOperator::Negate;
    BinaryOperator binary = BinaryOperator::Add;
    Conversion conversion = Conversion::Widen;
    /// A literal, or arithmetic on literals, that has not got its type yet.
    /// Only the checker sees these.
    bool isUntyped = false;
};

enum class StmtKind : uint8_t {
    Block,    ///< statements
    Local,    ///< `local` = value
    Assign,   ///< target = value, or target `binary`= value when compound
    Expr,     ///< value, with its result unused
    If,       ///< if (value) body else elseBody
    While,    ///< while (value) body
    ForRange, ///< for (local in value..end) body
    ForEach,  ///< for (index, local in value) body, where value is a slice
    Return,   ///< return value
    Break,    ///< Leaves `loop`
    Continue, ///< Goes on with `loop`
    Defer,    ///< Runs body when the block ends
};

struct Stmt {
    StmtKind kind = StmtKind::Block;
    SourceRange range;
    List<Stmt*> statements;
    Local* local = nullptr;
    Local* index = nullptr;  ///< ForEach. May be null.
    Expr* target = nullptr;
    Expr* value = nullptr;
    Expr* end = nullptr;     ///< ForRange.
    Stmt* body = nullptr;
    Stmt* elseBody = nullptr;
    Stmt* loop = nullptr;    ///< Break and Continue.
    BinaryOperator binary = BinaryOperator::Add;
    bool isCompound = false;
    bool isInclusive = false; ///< ForRange.
    bool byPointer = false;   ///< ForEach: `local` is a pointer to the element.
};

struct Function {
    std::string_view name;
    std::string linkName;
    const FunctionDecl* declaration = nullptr;
    StructInfo* owner = nullptr;
    const Type* result = nullptr;
    std::vector<Local*> parameters;
    std::vector<Expr*> defaults; ///< One for each parameter. May be null.
    const Type* type = nullptr;
    bool isExtern = false;
    bool isVariadic = false;
    bool isUnsafe = false;
    bool isExported = false;
    Stmt* body = nullptr; ///< Null when defined elsewhere.
};

/// Everything that code generation needs from one module.
struct Program {
    explicit Program(uint16_t pointerBits) : types(pointerBits) {}

    const SourceFile* file = nullptr;
    /// Whether the system has the functions that float128 arithmetic needs.
    bool hasFloat128 = true;
    TypeTable types;
    Arena arena;
    std::deque<llvm::APSInt> integers;
    std::deque<llvm::APFloat> reals;
    std::deque<std::string> texts;
    std::deque<Function> functions;
    std::deque<Global> globals;
    std::deque<StructInfo> structs;
    Function* main = nullptr; ///< May be null.
};

} // namespace crucio
