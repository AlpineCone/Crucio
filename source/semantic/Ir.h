#pragma once

#include "semantic/Types.h"
#include "syntax/Ast.h"

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APSInt.h>

#include <deque>
#include <optional>
#include <string>

namespace crucio {

// The checked form of a program. Names are resolved, every expression has its
// final type, and every conversion and address is written out. Code generation
// relies on that and reports no errors in the program.

enum class State : uint8_t { New, Busy, Done };

struct Function;
struct Module;
struct Stmt;

struct Local {
    std::string_view name;
    const Type* type = nullptr;
    SourceRange range; ///< The name in the declaration.
    bool isMutable = false;
    bool isEscaping = false;           ///< A parameter with `@escapes`: may be kept after the call.
    struct Global* constant = nullptr; ///< After `comptime val`, what holds the value.
};

struct Expr;

struct Global {
    std::string_view name;
    const Type* type = nullptr;
    bool isMutable = false;
    Expr* value = nullptr; ///< A constant.
    const GlobalDecl* declaration = nullptr;
    Module* module = nullptr;
    State state = State::New;
    bool isExtern = false; ///< Defined in C. Has no `value`.
    bool isExported = false; ///< C knows it as `linkName`.
    bool isPublic = false;
    std::string section; ///< Where it goes. Empty for the usual place.
    bool isThreadLocal = false;
    std::string linkName;
};

struct Field {
    std::string_view name;
    const Type* type = nullptr;
    Expr* defaultValue = nullptr; ///< May be null.
    bool isPublic = false;
    bool isEscaping = false; ///< Has `@escapes`: holds only pointers to what lives always.
    uint64_t offset = 0;   ///< Known when `isPlaced` is set.
    bool isShared = false; ///< In a union: other fields use the same memory.
    unsigned bitCount = 0; ///< Of a bit-field of C. 0 for all others.
    unsigned firstBit = 0; ///< In the byte at `offset`.
};

/// What stands for a parameter of generic code. Exactly one of the two is set.
struct GenericArgument {
    std::string_view name;
    const Type* type = nullptr;
    Expr* value = nullptr;
    /// Whether this is not a real argument, but stands for any while the generic
    /// code itself is checked.
    bool isAbstract = false;
};
using GenericArguments = std::vector<GenericArgument>;

/// What all types with a declaration have in common.
struct TypeInfo {
    std::string_view name;
    Module* module = nullptr;
    const Type* type = nullptr;
    std::map<std::string_view, Function*> methods;
    State state = State::New;
    const Node* origin = nullptr; ///< The declaration.
    GenericArguments arguments;   ///< If the declaration is generic.
    bool isAbstract = false;      ///< Whether this exists only to check generic code.
    bool isIdentity = false;      ///< Whether its parameters stand for themselves.
    std::vector<TypeInfo*> interfaces; ///< Declared ones, and those they include.
    State bases = State::New;          ///< Whether `interfaces` is ready.
    State conformance = State::New;    ///< Whether the methods were compared with them.
};

struct InterfaceInfo : TypeInfo {
    const InterfaceDecl* declaration = nullptr;
    /// All methods, with those of the interfaces it includes in front.
    std::vector<Function*> slots;
};

/// The parameter of generic code as a type.
struct ParameterInfo : TypeInfo {
    const GenericParameter* declaration = nullptr;
    const GenericArguments* scope = nullptr; ///< What its bounds may refer to.
};

/// The methods with which a type implements an interface. Null where a method
/// cannot be called through the interface.
struct MethodTable {
    std::string name;
    std::vector<const Function*> methods;
};

struct StructInfo : TypeInfo {
    const StructDecl* declaration = nullptr;
    List<Field> fields;
    State defaults = State::New; ///< Whether `defaultValue` of the fields is ready.

    bool isUnion = false;
    bool isPacked = false; ///< Has no space between its fields.
    bool isPlaced = false; ///< Whether the size, alignment and offsets are known.
    /// Whether the fields are not simply one after the other.
    bool hasOwnLayout = false;
    uint64_t size = 0;
    uint64_t alignment = 1; ///< Before `isPlaced`, the lowest that it may be.

    // For structs and unions from C headers. A literal may leave out their
    // fields, which are then zero and null in `items`.
    bool isForeign = false;
    std::string nameInC{}; ///< With `struct` where C needs it. Empty if it has none.
    bool isOpaque = false; ///< Only declared, so nothing is known about it.
    std::map<std::string_view, std::string> hidden; ///< Unusable fields, and why.
    bool hidesPointer = false; ///< Whether one of those may be a pointer.
};

struct Variant {
    std::string_view name;
    List<const Type*> payload;
    const llvm::APSInt* value = nullptr; ///< What is stored, in the width of the tag.
    /// The enum that declared it and its place there. Differs from this enum
    /// only in a set of errors.
    const Type* origin = nullptr;
    uint32_t originIndex = 0;
};

/// An enum of the program, or a set of errors: all variants of several enums,
/// which the compiler makes for functions that return `!T`.
struct EnumInfo : TypeInfo {
    const EnumDecl* declaration = nullptr; ///< Null for a set.
    List<Variant> variants;
    const Type* tag = nullptr; ///< The integer type that tells the variants apart.
    bool hasPayload = false;   ///< Whether any variant has data.
    List<const Type*> members; ///< The enums in a set.
};

/// Data of the matched variant that an arm of a `switch` gives a name to.
struct SwitchBinding {
    Local* local = nullptr;
    uint32_t variant = 0;
    uint32_t index = 0;
    bool byPointer = false;
};
struct SwitchCase {
    const llvm::APSInt* low = nullptr; ///< For enums, the value of the tag.
    const llvm::APSInt* high = nullptr;
    Expr* text = nullptr; ///< Instead of numbers, when strings are compared.
};
struct SwitchBranch {
    List<SwitchCase> cases; ///< Empty for `else`.
    List<SwitchBinding> bindings;
    Expr* value = nullptr; ///< Null when `body` is set.
    Stmt* body = nullptr;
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
    Temporary, ///< The value of a, kept in `local` until the block around the statement ends.
    // Values
    Type,     ///< `made`, as a value of the type `Type`
    Function, ///< `function`
    Capture,  ///< `function`, together with where the variables are that it captures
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
    Struct,   ///< items, one for each field. They run in the order of their ranges. Null for zero.
    Array,    ///< items, one for each element
    Fill,     ///< a, repeated for every element
    Coalesce, ///< a ?? b
    If,       ///< if (a) b else c
    Jump,     ///< `jump`, which never finishes
    Never,    ///< a, which never finishes, where a value of another type is wanted
    Variant,  ///< The variant `index` of an enum, with items as its data
    Switch,   ///< Picks one of `branches` by the value of a
    Try,      ///< The value of result a, or leaves the function with its error
    Catch,    ///< The value of result a; or with its error in `local`, b or `body`
    VolatileRead,  ///< *a, always and exactly once
    VolatileWrite, ///< *a = b, always and exactly once
    Uninitialized, ///< Memory as it happens to be
    Offset,   ///< Pointer a, moved by b elements
    MakeSlice, ///< Pointer a and length b
    CallMethod, ///< The method `index` of the interface pointer that is the first argument
    Unknown,   ///< A constant that differs for each use of generic code. Never generated.
};

enum class Conversion : uint8_t {
    Widen,     ///< Number to a wider number that holds every value.
    Cast,      ///< Checked conversion between numbers and characters.
    Truncate,  ///< Keeps the low bits.
    Wrap,      ///< T to ?T.
    Succeed,   ///< T to !T.
    Unwrap,    ///< ?T to T where the checker has proved that it is not null.
    Reinterpret, ///< The same bytes as another type of the same size.
    Implement, ///< *T to *I, with `table`.
    Capture,   ///< A function to one of a capturing type.
    Relax,     ///< The same bits: *var T to *T, *T to *void, or []var T to []T.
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
        const MethodTable* table;
        const Type* made;
    };
    List<SwitchBranch> branches; ///< Switch
    bool byAddress = false;      ///< Switch: a is a place that bindings point into.
    Stmt* body = nullptr;        ///< Catch
    std::string_view text;
    UnaryOperator unary = UnaryOperator::Negate;
    BinaryOperator binary = BinaryOperator::Add;
    Conversion conversion = Conversion::Widen;
    bool inUnsafe = false;
    /// A literal, or arithmetic on literals, that has not got its type yet.
    /// Only the checker sees these.
    bool isUntyped = false;
    /// The type of a literal from C where the code does not ask for another.
    const Type* natural = nullptr;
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
    Fail,     ///< Leaves the function with the error `value`.
    Break,    ///< Leaves `loop`
    Continue, ///< Goes on with `loop`
    Defer,    ///< Runs body when the block ends, or only after an error
    Asm,      ///< `code` of the processor, with `operands`
};

/// What inline assembly reads, writes or changes.
struct AssemblyOperand {
    AsmOperand::Kind kind = AsmOperand::Kind::In;
    std::string_view place;  ///< A register, "reg" for any, or "memory".
    Expr* value = nullptr;   ///< A place, except for In. Null for Clobber.
};

/// The bit-field that this place is, or null.
inline const Field* bitFieldOf(const Expr* place) {
    if (place->kind != ExprKind::Field || !place->a->type->is(TypeKind::Struct)) {
        return nullptr;
    }
    const Field& field = place->a->type->structure->fields[place->index];
    return field.bitCount != 0 ? &field : nullptr;
}

/// Whether a bit-field can hold a number.
inline bool fitsBits(const llvm::APSInt& value, const Field& field) {
    return field.type->isSigned ? value.getSignificantBits() <= field.bitCount
                                : !value.isNegative() && value.getActiveBits() <= field.bitCount;
}

/// `{1}` or `{1:w}` in inline assembly.
struct AssemblyReference {
    size_t operand = 0;
    char modifier = 0; ///< The letter after the ':', or 0.
    size_t length = 0; ///< Of the whole text.
};

/// Reads one that starts at a '{'. Other braces belong to the assembly.
inline std::optional<AssemblyReference> readReference(std::string_view text, size_t start) {
    AssemblyReference result;
    size_t at = start + 1;
    for (; at < text.size() && text[at] >= '0' && text[at] <= '9' && at < start + 4; ++at) {
        result.operand = result.operand * 10 + static_cast<size_t>(text[at] - '0');
    }
    if (at == start + 1) {
        return std::nullopt;
    }
    if (at + 1 < text.size() && text[at] == ':' && text[at + 1] >= 'a' && text[at + 1] <= 'z') {
        result.modifier = text[at + 1];
        at += 2;
    }
    if (at >= text.size() || text[at] != '}') {
        return std::nullopt;
    }
    result.length = at + 1 - start;
    return result;
}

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
    std::string_view code;   ///< Asm.
    List<AssemblyOperand> operands;
    BinaryOperator binary = BinaryOperator::Add;
    bool isCompound = false;
    bool isInclusive = false; ///< ForRange.
    bool onErrorOnly = false; ///< Defer.
    bool byPointer = false;   ///< ForEach: `local` is a pointer to the element.
    bool inUnsafe = false;
};

struct Function {
    std::string_view name;
    Module* module = nullptr;
    const SourceFile* file = nullptr; ///< Where all ranges in the body are.
    bool isPublic = false;
    std::string linkName;
    const FunctionDecl* declaration = nullptr;
    TypeInfo* owner = nullptr;
    /// Null while the errors of a function that returns `!T` are not known.
    const Type* result = nullptr;
    const Type* success = nullptr; ///< `result` without its errors.
    bool isFallible = false;
    bool infersErrors = false;
    std::vector<const Type*> errors; ///< Enums found so far, if they are inferred.
    State signature = State::New;
    State check = State::New;        ///< Of the body.
    std::vector<Local*> parameters;
    bool isTest = false;
    std::vector<Local*> captures; ///< Of an inline function: the variables around it that it uses.
    std::vector<Expr*> defaults; ///< One for each parameter. May be null.
    const Type* type = nullptr;
    GenericArguments arguments;
    bool isTemplate = false;    ///< Has parameters that are not filled in.
    bool isAbstract = false;    ///< Exists only to check generic code.
    bool isIdentity = false;    ///< Its own parameters stand for themselves.
    bool isRequirement = false; ///< A method of an interface.
    bool isExtern = false;
    bool isBridge = false; ///< Clang makes it, to help with a function of C.
    bool isVariadic = false;
    bool isUnsafe = false;
    bool escapes = false; ///< Has `@escapes`: the result does not depend on the arguments.
    bool isExported = false;
    bool isUsed = false;  ///< Whether anything calls it or takes its address.
    Stmt* body = nullptr; ///< Null when defined elsewhere.
    uint64_t stepLimit = 0; ///< How much work it may do while compiling. 0 for the usual limit.
    bool isUncertain = false; ///< Whether parts of its body depend on parameters without a value.
    bool isBroken = false;  ///< Whether an error was found in the body.
    bool isNaked = false;   ///< Has only assembly, and nothing around it.
    std::string section;    ///< Where its code goes. Empty for the usual place.
};

/// What a program is built for, by the names that `target` uses.
struct TargetNames {
    bool hasSystem() const { return operatingSystem != "None"; }

    std::string operatingSystem = "Linux";
    std::string architecture = "X64";
    std::string buildMode = "Debug";
    bool isAndroid = false;
};

/// Everything that code generation needs from all modules.
struct Program {
    explicit Program(uint16_t pointerBits) : types(pointerBits) {}

    const SourceFile* file = nullptr; ///< The first one.
    /// Whether the system has the functions that float128 arithmetic needs.
    bool hasFloat128 = true;
    TargetNames target;
    /// Where the stack of the checker starts, and how much of it may be used.
    uintptr_t stackStart = 0;
    uintptr_t stackSize = 0;
    TypeTable types;
    Arena arena;
    std::deque<llvm::APSInt> integers;
    std::deque<llvm::APFloat> reals;
    std::deque<std::string> texts;
    std::deque<Function> functions;
    std::deque<Global> globals;
    std::deque<StructInfo> structs;
    std::deque<EnumInfo> enums;
    std::deque<InterfaceInfo> interfaces;
    std::deque<ParameterInfo> parameters;
    std::deque<GenericArguments> scopes;
    std::deque<MethodTable> tables;
    Function* main = nullptr; ///< May be null.
    Function* trapHandler = nullptr; ///< May be null.
    std::vector<Function*> tests;
    Function* startTest = nullptr; ///< In `std.testing`. Null if there are no tests.
    Function* endTest = nullptr;
};

} // namespace crucio
