#include "semantic/Types.h"

#include <format>
#include <utility>

namespace crucio {

TypeTable::TypeTable(uint16_t pointerBits) {
    error = builtin("<error>", {.kind = TypeKind::Error});
    voidType = builtin("void", {.kind = TypeKind::Void});
    typeType = arena.create<Type>(Type{.kind = TypeKind::Type, .name = "Type"});
    never = builtin("never", {.kind = TypeKind::Never});
    boolean = builtin("bool", {.kind = TypeKind::Bool});

    const auto integer = [&](std::string_view name, uint16_t bits, bool isSigned) {
        return builtin(name, {.kind = TypeKind::Integer, .bits = bits, .isSigned = isSigned});
    };
    integer("int8", 8, true);
    integer("int16", 16, true);
    int32 = integer("int32", 32, true);
    int64 = integer("int64", 64, true);
    integer("int128", 128, true);
    integer("uint8", 8, false);
    integer("uint16", 16, false);
    integer("uint32", 32, false);
    integer("uint64", 64, false);
    integer("uint128", 128, false);
    isize = builtin("isize", {.kind = TypeKind::Integer, .bits = pointerBits, .isSigned = true,
                              .isPointerSized = true});
    usize = builtin("usize", {.kind = TypeKind::Integer, .bits = pointerBits, .isPointerSized = true});

    builtin("float16", {.kind = TypeKind::Float, .bits = 16});
    builtin("float32", {.kind = TypeKind::Float, .bits = 32});
    float64 = builtin("float64", {.kind = TypeKind::Float, .bits = 64});
    builtin("float128", {.kind = TypeKind::Float, .bits = 128});
    char8 = builtin("char8", {.kind = TypeKind::Character, .bits = 8});
    builtin("char16", {.kind = TypeKind::Character, .bits = 16});
    char32 = builtin("char32", {.kind = TypeKind::Character, .bits = 32});
    string = slice(char8, false);
    builtins.emplace("string", string);
    builtins.erase("<error>");
}

const Type* TypeTable::builtin(std::string_view name, Type type) {
    type.name = name;
    const Type* made = arena.create<Type>(type);
    builtins.emplace(name, made);
    return made;
}

const Type* TypeTable::find(std::string_view name) const {
    const auto found = builtins.find(name);
    return found != builtins.end() ? found->second : nullptr;
}

const Type* TypeTable::unique(TypeKind kind, bool isMutable, const Type* element, uint64_t length) {
    if (element->isError()) {
        return element;
    }
    const Type*& type = compound[{kind, isMutable, element, length}];
    if (type == nullptr) {
        type = arena.create<Type>(
            Type{.kind = kind, .isMutable = isMutable, .element = element, .length = length});
    }
    return type;
}

const Type* TypeTable::pointer(const Type* target, bool isMutable) {
    return unique(TypeKind::Pointer, isMutable, target, 0);
}
const Type* TypeTable::slice(const Type* element, bool isMutable) {
    return unique(TypeKind::Slice, isMutable, element, 0);
}
const Type* TypeTable::array(const Type* element, uint64_t length) {
    return unique(TypeKind::Array, false, element, length);
}
const Type* TypeTable::vector(const Type* element, uint64_t length) {
    return unique(TypeKind::Vector, false, element, length);
}
const Type* TypeTable::optional(const Type* value) {
    return unique(TypeKind::Optional, false, value, 0);
}

const Type* TypeTable::function(const Type* result, const std::vector<const Type*>& parameters, bool isCapturing) {
    if (result->isError()) {
        return result;
    }
    for (const Type* parameter : parameters) {
        if (parameter->isError()) {
            return parameter;
        }
    }
    const Type*& type = functions[{result, parameters, isCapturing}];
    if (type == nullptr) {
        type = arena.create<Type>(Type{
            .kind = isCapturing ? TypeKind::Capturing : TypeKind::Function, .element = result, .parameters = arena.copy(parameters)});
    }
    return type;
}

const Type* TypeTable::result(const Type* value, const Type* failure) {
    if (value->isError() || failure->isError()) {
        return error;
    }
    const Type*& type = results[{value, failure}];
    if (type == nullptr) {
        type = arena.create<Type>(Type{.kind = TypeKind::Result, .element = value, .failure = failure});
    }
    return type;
}

const Type* TypeTable::enumeration(std::string_view name, EnumInfo* info) {
    return arena.create<Type>(Type{.kind = TypeKind::Enum, .enumeration = info, .name = name});
}

const Type* TypeTable::interface(std::string_view name, TypeInfo* info) {
    return arena.create<Type>(Type{.kind = TypeKind::Interface, .info = info, .name = name});
}

const Type* TypeTable::parameter(std::string_view name, TypeInfo* info) {
    return arena.create<Type>(Type{.kind = TypeKind::Parameter, .info = info, .name = name});
}

const Type* TypeTable::interfacePointer(const Type* interface, bool isMutable) {
    return unique(TypeKind::InterfacePointer, isMutable, interface, 0);
}

const Type* TypeTable::structure(std::string_view name, StructInfo* info) {
    return arena.create<Type>(Type{.kind = TypeKind::Struct, .structure = info, .name = name});
}

std::string toString(const Type* type) {
    // A function type inside a prefix needs parentheses, or the prefix would
    // belong to its result.
    const auto inner = [&] {
        const std::string text = toString(type->element);
        return type->element->isCallable() ? std::format("({})", text) : text;
    };
    switch (type->kind) {
    case TypeKind::Pointer:
    case TypeKind::InterfacePointer: return (type->isMutable ? "*var " : "*") + inner();
    case TypeKind::Slice:
        if (!type->isMutable && type->element->is(TypeKind::Character) && type->element->bits == 8) {
            return "string";
        }
        return (type->isMutable ? "[]var " : "[]") + inner();
    case TypeKind::Array: 
        return type->length >= unknownLength ? "[?]" + inner() : std::format("[{}]{}", type->length, inner());
    case TypeKind::Vector:
        return std::format("vector<{}, {}>", toString(type->element), type->length >= unknownLength ? "?" : std::to_string(type->length));
    case TypeKind::Optional: return "?" + inner();
    case TypeKind::Result: return std::format("{}!{}", type->failure->name, inner());
    case TypeKind::Function:
    case TypeKind::Capturing: {
        std::string text = type->is(TypeKind::Capturing) ? "capturing " : "";
        text += (type->element->is(TypeKind::Capturing) ? inner() : toString(type->element)) + "(";
        for (size_t i = 0; i < type->parameters.size(); ++i) {
            text += (i == 0 ? "" : ", ") + toString(type->parameters[i]);
        }
        return text + ")";
    }
    default: return std::string(type->name);
    }
}

std::string withArticle(const Type* type) {
    const std::string name = toString(type);
    return (std::string_view("aeioAEIO").contains(name[0]) ? "an " : "a ") + name;
}

} // namespace crucio
