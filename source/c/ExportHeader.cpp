#include "c/ExportHeader.h"

#include "c/Calls.h"
#include "semantic/Module.h"

#include <llvm/ADT/StringExtras.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <map>
#include <set>
#include <vector>

namespace crucio {

namespace {

/// Names that a parameter, a field or a type cannot have in C or in C++.
bool isReserved(std::string_view name) {
    static const std::set<std::string_view> words = {
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case", "catch",
        "char", "char16_t", "char32_t", "char8_t", "class", "co_await", "co_return", "co_yield", "compl", "concept",
        "const", "const_cast", "consteval", "constexpr", "constinit", "continue", "decltype", "default", "delete",
        "do", "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "float", "for",
        "friend", "goto", "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
        "nullptr", "operator", "or", "or_eq", "private", "protected", "ptrdiff_t", "public", "register",
        "reinterpret_cast", "requires", "restrict", "return", "short", "signed", "size_t", "sizeof", "static",
        "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local", "throw", "true",
        "try", "typedef", "typeid", "typename", "typeof", "typeof_unqual", "union", "unsigned", "using", "virtual",
        "void", "volatile", "wchar_t", "while", "xor", "xor_eq", "NULL", "errno", "stdin", "stdout", "stderr"};
    return words.contains(name);
}

std::string safeName(std::string_view name) { return std::string(name) + (isReserved(name) ? "_" : ""); }

class HeaderWriter {
public:
    HeaderWriter(const Program& program, const std::string& path) : program(program), path(path) {}

    std::string run() {
        std::string functions;
        for (const Function& function : program.functions) {
            if (function.isExported && function.isPublic) {
                taken.insert(function.linkName);
                pass(function.type);
            }
        }
        for (const Function& function : program.functions) {
            if (function.isExported && function.isPublic) {
                functions += "\n" + comment(function) + prototype(function) + ";\n";
            }
        }
        if (functions.empty()) {
            return "";
        }
        // The fields of one type can need others, which are added while this runs.
        for (size_t i = 0; i < pending.size(); ++i) {
            define(*pending[i]);
        }

        std::string guard = "CRUCIO_";
        for (const char c : std::filesystem::path(path).filename().string()) {
            guard += std::isalnum(static_cast<unsigned char>(c)) != 0
                         ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                         : '_';
        }
        std::string out = "// Made by the Crucio compiler. Changes are lost when the library is built again.\n\n";
        out += std::format("#ifndef {0}\n#define {0}\n\n#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n", guard);
        for (const std::string& header : headers) {
            out += "#include " + header + "\n";
        }
        out += "\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n";
        if (!declarations.empty()) {
            out += "\n" + declarations;
        }
        return out + definitions + functions + "\n#ifdef __cplusplus\n}\n#endif\n\n#endif\n";
    }

private:
    const Program& program;
    const std::string& path;
    std::map<const Type*, std::string> names;
    std::set<std::string> taken;
    std::vector<const Type*> pending; ///< Structs whose fields C may see.
    std::set<const Type*> defined;
    std::set<const Type*> passed; ///< Structs that go to or from C by value.
    std::set<std::string> headers;
    std::string declarations;
    std::string definitions;

    // ------------------------------------------------------------ types

    /// Writes the declaration of `name` with this type. C puts what a pointer,
    /// an array or a function adds to a type around the name.
    std::string declare(const Type* type, const std::string& name, bool isConst = false) {
        switch (type->kind) {
        case TypeKind::Optional: return declare(type->element, name, isConst);
        case TypeKind::Pointer: {
            const Type* target = type->element;
            const std::string inner = std::string("*") + (isConst ? "const " : "") + name;
            return declare(isVisible(target) ? target : program.types.voidType,
                           target->is(TypeKind::Array) && isVisible(target) ? "(" + inner + ")" : inner, !type->isMutable);
        }
        case TypeKind::Array: return declare(type->element, std::format("{}[{}]", name, type->length), isConst);
        case TypeKind::Function: {
            if (!isCallable(type)) {
                return declare(program.types.voidType, std::string("*") + (isConst ? "const " : "") + name);
            }
            std::string parameters;
            for (const Type* parameter : type->parameters) {
                parameters += (parameters.empty() ? "" : ", ") + declare(parameter, "");
            }
            return declare(type->element, std::format("(*{}{})({})", isConst ? "const " : "", name,
                                                      parameters.empty() ? "void" : parameters));
        }
        default: return (isConst ? "const " : "") + nameOf(type) + (name.empty() ? "" : " ") + name;
        }
    }

    /// C has to know all fields of a struct that it gets by value.
    void pass(const Type* type) {
        if (type->is(TypeKind::Array)) {
            pass(type->element);
        } else if (type->is(TypeKind::Struct) && !type->structure->isForeign && existsInC(type)) {
            if (passed.insert(type).second) {
                for (const Field& field : type->structure->fields) {
                    pass(field.type);
                }
            }
        } else if (type->is(TypeKind::Function)) {
            pass(type->element);
            for (const Type* parameter : type->parameters) {
                pass(parameter);
            }
        }
    }

    /// Whether C can call such a function.
    bool isCallable(const Type* function) const {
        const auto isPassed = [this](const Type* type) { return isKnown(type) && !type->is(TypeKind::Array); };
        const Type* result = function->element;
        return (result->is(TypeKind::Void) || result->is(TypeKind::Never) || isPassed(result)) &&
               std::ranges::all_of(function->parameters, isPassed);
    }

    /// Whether C can name this type. A pointer to any other is a `void *` there.
    bool isVisible(const Type* type) const {
        switch (type->kind) {
        case TypeKind::Void:
        case TypeKind::Bool:
        case TypeKind::Integer:
        case TypeKind::Character:
        case TypeKind::Pointer:
        case TypeKind::Function:
        case TypeKind::Float: return true;
        case TypeKind::Vector: return existsInC(type);
        case TypeKind::Struct: return !type->structure->isForeign || !type->structure->nameInC.empty();
        case TypeKind::Enum: return type->enumeration->declaration != nullptr;
        case TypeKind::Array: return isVisible(type->element) && isKnown(type->element);
        case TypeKind::Optional: return type->isNullable();
        default: return false;
        }
    }

    /// Whether C can also hold a value of this type.
    bool isKnown(const Type* type) const {
        switch (type->kind) {
        case TypeKind::Void: return false;
        case TypeKind::Array: return type->length != 0 && isKnown(type->element);
        case TypeKind::Enum: return isVisible(type) && !type->enumeration->hasPayload;
        case TypeKind::Struct: return type->structure->isForeign ? isVisible(type) && !type->structure->isOpaque : isOpen(*type->structure);
        default: return isVisible(type);
        }
    }

    /// Whether C may see the fields of a struct: all of them are public, and C
    /// has their types.
    bool isOpen(const StructInfo& info) const {
        if (passed.contains(info.type)) {
            return true;
        }
        const bool isUnusual = info.hasOwnLayout && !info.isUnion;
        return !info.fields.empty() && !isUnusual && info.arguments.empty() && !info.declaration->isResource &&
               std::ranges::all_of(info.fields, [this](const Field& field) { return field.isPublic && isKnown(field.type); });
    }

    std::string nameOf(const Type* type) {
        switch (type->kind) {
        case TypeKind::Bool: return "bool";
        case TypeKind::Integer:
            if (type->isPointerSized) {
                return type->isSigned ? "ptrdiff_t" : "size_t";
            }
            if (type->bits == 128) {
                return type->isSigned ? "__int128" : "unsigned __int128";
            }
            return std::format("{}int{}_t", type->isSigned ? "" : "u", type->bits);
        case TypeKind::Float:
            return type->bits == 16 ? "_Float16" : type->bits == 32 ? "float" : type->bits == 64 ? "double"
                                      : program.target.architecture == "X64" ? "__float128" : "long double";
        case TypeKind::Character:
            return type->bits == 8 ? "char" : std::format("uint{}_t", type->bits);
        case TypeKind::Struct:
        case TypeKind::Vector:
        case TypeKind::Enum: break;
        default: return "void"; // Also never.
        }
        if (type->is(TypeKind::Struct) && type->structure->isForeign) {
            include(*type->structure->module);
            return type->structure->nameInC;
        }
        std::string& name = names[type];
        if (name.empty()) {
            name = pickName(type);
            const std::string known = name;
            if (type->is(TypeKind::Vector)) {
                const Type* lane = type->element;
                const uint64_t bytes = type->length * (lane->is(TypeKind::Bool) ? 1 : lane->bits / 8);
                declarations += std::format("typedef {} {} __attribute__((vector_size({})));\n",
                                            lane->is(TypeKind::Bool) ? "unsigned char" : nameOf(lane), known, bytes);
            } else if (type->is(TypeKind::Enum) && !type->enumeration->hasPayload) {
                declarations += commentBefore(*type->enumeration);
                declareEnum(*type->enumeration, known);
            } else {
                const bool showsFields = type->is(TypeKind::Struct) && isOpen(*type->structure);
                if (showsFields) {
                    pending.push_back(type);
                }
                declarations += std::format("{0}typedef {2} {1} {1};\n", showsFields ? "" : commentBefore(*infoOf(type)), known, keywordOf(type));
            }
            return known;
        }
        return name;
    }

    static const TypeInfo* infoOf(const Type* type) {
        return type->is(TypeKind::Struct) ? static_cast<const TypeInfo*>(type->structure) : type->enumeration;
    }

    static std::string_view keywordOf(const Type* type) {
        return type->is(TypeKind::Struct) && type->structure->isUnion ? "union" : "struct";
    }

    /// The name of a type, with that of its module if another one has it too.
    std::string pickName(const Type* type) {
        std::string name;
        for (const char c : toString(type)) {
            name += std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' ? c : '_';
        }
        name = safeName(name);
        if (!taken.insert(name).second) {
            name = (type->is(TypeKind::Vector) ? "" : infoOf(type)->module->name) + "_" + name;
            std::ranges::replace(name, '.', '_');
            while (!taken.insert(name).second) {
                name += '_';
            }
        }
        return name;
    }

    /// The size of an enum depends on the C compiler, so C gets the numbers and
    /// an integer type.
    void declareEnum(const EnumInfo& info, const std::string& name) {
        declarations += std::format("typedef {} {};\nenum {{", nameOf(info.tag), name);
        for (size_t i = 0; i < info.variants.size(); ++i) {
            std::string constant = std::format("{}_{}", name, info.variants[i].name);
            while (!taken.insert(constant).second) {
                constant += '_';
            }
            declarations += std::format("{} {} = {}", i == 0 ? "" : ",", constant, llvm::toString(*info.variants[i].value, 10));
        }
        declarations += " };\n";
    }

    /// Writes the fields of a struct, after the structs that it contains.
    void define(const Type& type) {
        if (!defined.insert(&type).second) {
            return;
        }
        std::string fields;
        for (const Field& field : type.structure->fields) {
            fields += "    " + declare(field.type, safeName(field.name)) + ";\n";
            const Type* inner = field.type;
            while (inner->is(TypeKind::Array)) {
                inner = inner->element;
            }
            if (inner->is(TypeKind::Struct) && !inner->structure->isForeign) {
                define(*inner);
            }
        }
        const StructInfo& info = *type.structure;
        std::string layout = info.isPacked ? " __attribute__((packed))" : "";
        if (!info.isUnion && info.alignment > 1 && info.hasOwnLayout) {
            layout += std::format(" __attribute__((aligned({})))", info.alignment);
        }
        definitions += std::format("\n{}{} {} {{\n{}}}{};\n", commentBefore(info), keywordOf(&type), names[&type], fields, layout);
    }

    void include(const Module& header) {
        if (header.headerPath.empty()) {
            headers.insert('<' + header.name + '>');
            return;
        }
        std::error_code failure;
        const std::filesystem::path folder = std::filesystem::absolute(path, failure).parent_path();
        const std::filesystem::path local = std::filesystem::relative(header.headerPath, folder, failure);
        headers.insert('"' + (failure || local.empty() ? header.headerPath : local.generic_string()) + '"');
    }

    // ------------------------------------------------------------ functions

    std::string prototype(const Function& function) {
        std::string parameters;
        for (const Local* parameter : function.parameters) {
            std::string name = parameter->name == "_" ? "" : safeName(parameter->name);
            parameters += (parameters.empty() ? "" : ", ") + declare(parameter->type, name);
        }
        return declare(function.result, std::format("{}({})", function.linkName, parameters.empty() ? "void" : parameters));
    }

    std::string comment(const Function& function) { return commentAt(*function.module, function.declaration); }
    static std::string commentBefore(const TypeInfo& info) {
        return info.origin != nullptr ? commentAt(*info.module, info.origin) : "";
    }

    /// The lines with '///' right before a declaration.
    static std::string commentAt(const Module& module, const Node* declaration) {
        const std::string_view text = module.file->text();
        uint32_t end = module.tree.source.tokens[declaration->firstToken].range.begin;
        std::string result;
        const std::vector<SourceRange>& comments = module.tree.source.comments;
        auto next = std::ranges::upper_bound(comments, end, {}, &SourceRange::begin);
        while (next != comments.begin()) {
            const SourceRange range = *--next;
            const std::string_view between = text.substr(range.end, end - range.end);
            const std::string_view line = text.substr(range.begin, range.end - range.begin);
            if (between.find_first_not_of(" \t\r\n") != std::string_view::npos || std::ranges::count(between, '\n') > 1 ||
                !line.starts_with("///")) {
                break;
            }
            // A '\' at the end would make C read the next line as a comment too.
            const size_t last = line.find_last_not_of(" \t\r\\");
            result = std::string(line.substr(0, last + 1)) + "\n" + result;
            end = range.begin;
        }
        return result;
    }
};

} // namespace

std::string makeExportHeader(const Program& program, const std::string& path) {
    return HeaderWriter(program, path).run();
}

} // namespace crucio
