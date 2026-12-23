#pragma once

#include "syntax/Arena.h"

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace crucio {

struct StructInfo;
struct EnumInfo;
struct TypeInfo;

enum class TypeKind : uint8_t {
    Error,     ///< Stands for code that was already reported. Goes with anything.
    Void,
    Never,
    Bool,
    Integer,
    Float,
    Character,
    Pointer,
    Slice,
    Array,
    Vector,    ///< Numbers or bools that are computed with all at once.
    Optional,
    Function,
    Capturing, ///< A function that can use variables of the function that made it.
    Struct,
    Enum,
    Result,    ///< A value or an error.
    Interface, ///< Only behind a pointer, as the next one.
    InterfacePointer, ///< The address of a value and the methods of its type.
    Parameter, ///< Stands for any type, while generic code is checked.
    Type,      ///< What a function that builds a type returns. Exists only while compiling.
};

/// An array whose length is a parameter of generic code has a length from here
/// on, so that different parameters give different types.
constexpr uint64_t unknownLength = uint64_t{1} << 62;

/// Types are unique: two types are the same exactly when their pointers are.
struct Type {
    TypeKind kind = TypeKind::Error;
    uint16_t bits = 0;            ///< Integer, Float and Character.
    bool isSigned = false;        ///< Integer.
    bool isPointerSized = false;  ///< usize and isize.
    bool isMutable = false;       ///< Pointer, InterfacePointer and Slice: whether it can be written through.
    const Type* element = nullptr; ///< Pointer, Slice, Array, Vector, Optional and Result; result of Function and Capturing.
    uint64_t length = 0;          ///< Array and Vector.
    std::span<const Type* const> parameters{}; ///< Function and Capturing.
    StructInfo* structure = nullptr;         ///< Struct.
    EnumInfo* enumeration = nullptr;         ///< Enum.
    const Type* failure = nullptr;           ///< Result: the enum of its errors.
    TypeInfo* info = nullptr;                ///< Interface and Parameter.
    std::string_view name{};      ///< Built-in types and those with a declaration.

    bool is(TypeKind wanted) const { return kind == wanted; }
    /// Has elements in a row, in its own memory.
    bool isRow() const { return kind == TypeKind::Array || kind == TypeKind::Vector; }
    bool isCallable() const { return kind == TypeKind::Function || kind == TypeKind::Capturing; }
    bool isError() const { return kind == TypeKind::Error; }
    bool isNumber() const { return kind == TypeKind::Integer || kind == TypeKind::Float; }
    /// An optional that needs no flag, because null can stand for "absent".
    bool isNullable() const {
        return kind == TypeKind::Optional &&
               (element->kind == TypeKind::Pointer || element->kind == TypeKind::Function);
    }
};

/// Creates types and keeps them unique.
class TypeTable {
public:
    explicit TypeTable(uint16_t pointerBits);
    TypeTable(const TypeTable&) = delete;
    TypeTable& operator=(const TypeTable&) = delete;

    const Type* error;
    const Type* voidType;
    const Type* typeType;
    const Type* never;
    const Type* boolean;
    const Type* int32;
    const Type* int64;
    const Type* usize;
    const Type* isize;
    const Type* float64;
    const Type* char8;
    const Type* char32;
    const Type* string; ///< []char8

    /// A built-in type by name, or null.
    const Type* find(std::string_view name) const;

    const Type* pointer(const Type* target, bool isMutable);
    const Type* slice(const Type* element, bool isMutable);
    const Type* array(const Type* element, uint64_t length);
    const Type* vector(const Type* element, uint64_t length);
    const Type* optional(const Type* value);
    const Type* function(const Type* result, const std::vector<const Type*>& parameters, bool isCapturing = false);
    const Type* result(const Type* value, const Type* failure);
    /// Every call makes a new type, because these are told apart by name.
    const Type* structure(std::string_view name, StructInfo* info);
    const Type* enumeration(std::string_view name, EnumInfo* info);
    const Type* interface(std::string_view name, TypeInfo* info);
    const Type* parameter(std::string_view name, TypeInfo* info);
    const Type* interfacePointer(const Type* interface, bool isMutable);

private:
    Arena arena;
    std::map<std::string_view, const Type*> builtins;
    using Key = std::tuple<TypeKind, bool, const Type*, uint64_t>;
    std::map<Key, const Type*> compound;
    std::map<std::tuple<const Type*, std::vector<const Type*>, bool>, const Type*> functions;
    std::map<std::pair<const Type*, const Type*>, const Type*> results;

    const Type* builtin(std::string_view name, Type type);
    const Type* unique(TypeKind kind, bool isMutable, const Type* element, uint64_t length);
};

/// What an operator works on: the element of a vector, or any other type itself.
inline const Type* laneOf(const Type* type) { return type->is(TypeKind::Vector) ? type->element : type; }

/// The type as it is written in code.
std::string toString(const Type* type);

/// The same with 'a' or 'an' in front.
std::string withArticle(const Type* type);

} // namespace crucio
