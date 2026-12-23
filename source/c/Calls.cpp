#include "c/Calls.h"

#include <algorithm>
#include <format>

namespace crucio {

bool existsInC(const Type* type) {
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Integer:
    case TypeKind::Float:
    case TypeKind::Character:
    case TypeKind::Pointer:
    case TypeKind::Function: return true;
    case TypeKind::Optional: return type->isNullable();
    case TypeKind::Enum: return !type->enumeration->hasPayload && type->enumeration->tag != nullptr;
    case TypeKind::Array: return type->length != 0 && existsInC(type->element);
    case TypeKind::Vector: {
        const uint64_t bytes = type->length * (type->element->is(TypeKind::Bool) ? 1 : type->element->bits / 8);
        return (bytes == 8 || bytes == 16 || bytes == 32 || bytes == 64) && type->element->bits != 128;
    }
    case TypeKind::Struct: {
        const StructInfo& info = *type->structure;
        if (info.isForeign) {
            return !info.nameInC.empty() && !info.isOpaque;
        }
        return !info.fields.empty() &&
               std::ranges::all_of(info.fields, [](const Field& field) { return existsInC(field.type); });
    }
    default: return false;
    }
}

bool holdsPointer(const Type* type) {
    while (type->is(TypeKind::Array) || type->is(TypeKind::Optional)) {
        type = type->element;
    }
    return type->is(TypeKind::Pointer) || type->is(TypeKind::Function) ||
           (type->is(TypeKind::Struct) &&
            (type->structure->hidesPointer ||
             std::ranges::any_of(type->structure->fields, [](const Field& field) { return holdsPointer(field.type); })));
}

bool hasRulesInC(const Type* type) {
    return type->is(TypeKind::Struct) || type->is(TypeKind::Vector) ||
           (type->isNumber() && (type->bits == 128 || (type->is(TypeKind::Float) && type->bits == 16)));
}

bool needsClang(const Type* function) {
    // An array is not passed by value in C.
    const auto isPassed = [](const Type* type) { return !type->is(TypeKind::Array) && existsInC(type); };
    const Type* result = function->element;
    return function->is(TypeKind::Function) &&
           (hasRulesInC(result) || std::ranges::any_of(function->parameters, hasRulesInC)) &&
           (result->is(TypeKind::Void) || result->is(TypeKind::Never) || isPassed(result)) &&
           std::ranges::all_of(function->parameters, isPassed);
}

CallWriter::CallWriter(std::function<uint64_t(const Type*)> sizeOf)
    : sizeOf(std::move(sizeOf)),
      // Clang has no __float128 where long double is the same.
      written("#ifdef __SIZEOF_FLOAT128__\ntypedef __float128 crucioFloat128;\n#else\n"
              "typedef long double crucioFloat128;\n#endif\n") {}

std::string CallWriter::nameOf(const Type* type) {
    switch (type->kind) {
    case TypeKind::Bool: return "_Bool";
    case TypeKind::Integer:
        return type->bits == 128 ? type->isSigned ? "__int128" : "unsigned __int128"
                                 : std::format("__{}INT{}_TYPE__", type->isSigned ? "" : "U", type->bits);
    case TypeKind::Character: return std::format("__UINT{}_TYPE__", type->bits);
    case TypeKind::Float:
        return type->bits == 16 ? "_Float16" : type->bits == 32 ? "float" : type->bits == 64 ? "double" : "crucioFloat128";
    case TypeKind::Enum: return nameOf(type->enumeration->tag);
    case TypeKind::Pointer:
    case TypeKind::Function:
    case TypeKind::Optional: return "void *";
    case TypeKind::Void:
    case TypeKind::Never: return "void";
    default: break;
    }
    if (type->is(TypeKind::Struct) && type->structure->isForeign) {
        needsHeaders = true;
        return type->structure->nameInC;
    }
    if (const auto known = names.find(type); known != names.end()) {
        return known->second;
    }
    std::string name;
    if (type->is(TypeKind::Vector)) {
        const std::string lane = type->element->is(TypeKind::Bool) ? "unsigned char" : nameOf(type->element);
        name = std::format("crucioType{}", names.size());
        written += std::format("typedef {} {} __attribute__((vector_size({})));\n", lane, name, sizeOf(type));
    } else if (type->is(TypeKind::Array)) {
        const std::string element = nameOf(type->element);
        name = std::format("crucioType{}", names.size());
        written += std::format("typedef {} {}[{}];\n", element, name, type->length);
    } else {
        name = define(type, *type->structure);
    }
    // Clang must see the same type, or it would pass something else.
    written += std::format("_Static_assert(sizeof({}) == {}, \"\");\n", name, sizeOf(type));
    return names[type] = name;
}

std::string CallWriter::define(const Type* type, const StructInfo& info) {
    std::string fields;
    for (size_t i = 0; i < info.fields.size(); ++i) {
        fields += std::format(" {} f{};", nameOf(info.fields[i].type), i);
    }
    const std::string name = std::format("{} crucioType{}", info.isUnion ? "union" : "struct", names.size());
    const uint64_t alignment = info.isPlaced && type->structure->hasOwnLayout ? info.alignment : 0;
    written += std::format("{} {{{} }}{}{};\n", name, fields, info.isPacked ? " __attribute__((packed))" : "",
                           alignment != 0 ? std::format(" __attribute__((aligned({})))", alignment) : "");
    return name;
}

/// The parameters of a function that this compiler calls, or that is called by it.
std::string CallWriter::parametersOf(const Type* function, std::string_view first) {
    std::string result(first);
    const auto add = [&](std::string text) { result += (result.empty() ? "" : ", ") + std::move(text); };
    if (hasRulesInC(function->element)) {
        add(nameOf(function->element) + " *result");
    }
    for (size_t i = 0; i < function->parameters.size(); ++i) {
        const Type* type = function->parameters[i];
        add(std::format("{} {}a{}", nameOf(type), hasRulesInC(type) ? "*" : "", i));
    }
    return result.empty() ? "void" : result;
}

void CallWriter::addCall(std::string_view name, const Type* function, std::span<const Type* const> more,
                         bool isVariadic) {
    isUsed = true;
    const Type* result = function->element;
    std::string parameters = parametersOf(function, "void *function");
    std::string types;
    std::string arguments;
    for (size_t i = 0; i < function->parameters.size() + more.size(); ++i) {
        const bool isMore = i >= function->parameters.size();
        const Type* type = isMore ? more[i - function->parameters.size()] : function->parameters[i];
        if (isMore) {
            parameters += std::format(", {} {}a{}", nameOf(type), hasRulesInC(type) ? "*" : "", i);
        } else {
            types += (i == 0 ? "" : ", ") + nameOf(type);
        }
        arguments += std::format("{}{}a{}", i == 0 ? "" : ", ", hasRulesInC(type) ? "*" : "", i);
    }
    types = types.empty() ? "void" : types + (isVariadic ? ", ..." : "");
    const bool viaMemory = hasRulesInC(result);
    const std::string type = nameOf(result);
    const bool isEmpty = result->is(TypeKind::Void) || result->is(TypeKind::Never);
    written += std::format("{} {}({}) {{ {}(({} (*)({}))function)({}); }}\n", viaMemory ? "void" : type, name, parameters,
                           viaMemory ? "*result = " : isEmpty ? "" : "return ", type, types, arguments);
}

void CallWriter::addFunction(std::string_view name, const Type* function, std::string_view body) {
    isUsed = true;
    const Type* result = function->element;
    const bool viaMemory = hasRulesInC(result);
    const std::string type = nameOf(result);
    const std::string inner = parametersOf(function, "");
    std::string parameters;
    std::string arguments = viaMemory ? "&result" : "";
    for (size_t i = 0; i < function->parameters.size(); ++i) {
        const Type* parameter = function->parameters[i];
        parameters += std::format("{}{} a{}", i == 0 ? "" : ", ", nameOf(parameter), i);
        arguments += std::format("{}{}a{}", arguments.empty() ? "" : ", ", hasRulesInC(parameter) ? "&" : "", i);
    }
    const bool isEmpty = result->is(TypeKind::Void) || result->is(TypeKind::Never);
    written += std::format("{} {}({});\n", viaMemory ? "void" : type, body, inner);
    written += std::format("{} {}({}) {{ {}{}({});{} }}\n", type, name, parameters.empty() ? "void" : parameters,
                           viaMemory ? type + " result; " : isEmpty ? "" : "return ", body, arguments,
                           viaMemory ? " return result;" : "");
}

} // namespace crucio
