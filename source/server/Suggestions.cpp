#include "server/Answers.h"
#include "syntax/Declarations.h"

#include <llvm/ADT/StringExtras.h>

#include <algorithm>
#include <format>
#include <set>

namespace crucio {

namespace json = llvm::json;

namespace {

/// The numbers that the protocol gives to kinds of suggestions.
int suggestionKind(const Definition& item) {
    switch (item.kind) {
    case NameKind::Module: return 9;
    case NameKind::Type:
        return item.type != nullptr && item.type->is(TypeKind::Enum) ? 13 : item.type != nullptr && item.type->is(TypeKind::Interface) ? 8 : 22;
    case NameKind::TypeParameter: return 25;
    case NameKind::Function: return 3;
    case NameKind::Builtin: return item.type != nullptr ? 5 : 3;
    case NameKind::Method: return 2;
    case NameKind::Field: return 5;
    case NameKind::Variant: return 20;
    case NameKind::Global: return item.isMutable ? 6 : 21;
    default: return 6;
    }
}

constexpr std::string_view typeNames[] = {
    "bool", "char8", "char16", "char32", "float16", "float32", "float64", "float128", "int8", "int16", "int32", "int64", "int128", "isize",
    "never", "string", "uint8", "uint16", "uint32", "uint64", "uint128", "usize", "vector", "void",
};

constexpr std::string_view builtinNames[] = {
    "cast", "truncate", "bitCast", "sizeOf", "alignOf", "typeInfo", "typeName", "embed", "compileError", "uninitialized", "offset", "sliceFrom",
    "volatileRead", "volatileWrite", "expect",
};

constexpr std::pair<std::string_view, std::string_view> attributes[] = {
    {"align", "@align(16): what the address of a struct is a multiple of"},
    {"escapes", "@escapes: a pointer that may be kept after the call"},
    {"naked", "@naked: a function with only assembly"},
    {"name", "@name(\"text\"): how the linker knows it"},
    {"packed", "@packed: a struct without space between its fields"},
    {"section", "@section(\".text\"): where the linker puts it"},
    {"stepLimit", "@stepLimit(1000000): how much work a function may do while compiling"},
    {"trapHandler", "@trapHandler: called when a check fails"},
};

/// A keyword, or a piece of code with places to fill in.
struct Snippet {
    std::string_view name;
    std::string_view code; ///< Empty for the name alone.
};

constexpr Snippet inFunctions[] = {
    {"if", "if (${1:condition})\n{\n    $0\n}"},
    {"while", "while (${1:condition})\n{\n    $0\n}"},
    {"for", "for (${1:item} in ${2:items})\n{\n    $0\n}"},
    {"switch", "switch (${1:value})\n{\n    ${2:.Name} => $0,\n}"},
    {"return", {}}, {"fail", {}}, {"break", {}}, {"continue", {}}, {"defer", {}}, {"errdefer", {}}, {"val", "val ${1:name} = $0;"},
    {"var", "var ${1:name} = $0;"}, {"try", {}}, {"catch", {}}, {"unsafe", {}}, {"comptime", {}}, {"true", {}}, {"false", {}}, {"null", {}},
    {"self", {}}, {"else", {}}, {"in", {}}, {"struct", {}}, {"asm", {}},
};

constexpr Snippet outside[] = {
    {"import", "import $0;"},
    {"pub", {}},
    {"struct", "struct ${1:Name}\n{\n    $0\n}"},
    {"resource", "resource struct ${1:Name}\n{\n    $0\n\n    pub void release(self) {}\n}"},
    {"enum", "enum ${1:Name}\n{\n    $0\n}"},
    {"interface", "interface ${1:Name}\n{\n    $0\n}"},
    {"union", {}},
    {"type", "type ${1:Name} = $0;"},
    {"test", "test \"${1:name}\"\n{\n    $0\n}"},
    {"extern", "extern \"C\"\n{\n    $0\n}"},
    {"unsafe", {}}, {"comptime", {}}, {"val", {}}, {"var", {}},
    {"main", "void main()\n{\n    $0\n}"},
};

/// Characters that the name before the cursor consists of.
bool isPartOfName(char c) { return llvm::isAlnum(c) || c == '_'; }

} // namespace

uint32_t placeForImport(const Module& module) {
    const std::string_view text = module.file->text();
    uint32_t place = 0;
    for (const Node* item : module.tree.items) {
        if (item->kind == NodeKind::ImportDecl || item->kind == NodeKind::HeaderImportDecl) {
            place = module.tree.source.tokens[item->endToken - 1].range.end;
        }
    }
    if (place != 0) {
        return static_cast<uint32_t>(std::min(text.find('\n', place), text.size() - 1) + 1);
    }
    // After the comment about the file.
    while (text.substr(place).starts_with("//")) {
        const size_t end = text.find('\n', place);
        if (end == std::string_view::npos) {
            return static_cast<uint32_t>(text.size());
        }
        place = static_cast<uint32_t>(end + 1);
    }
    return place;
}

std::string textForImport(const Module& module, const std::string& name) {
    const bool hasImports = std::ranges::any_of(module.tree.items, [](const Node* item) {
        return item->kind == NodeKind::ImportDecl || item->kind == NodeKind::HeaderImportDecl;
    });
    const uint32_t place = placeForImport(module);
    const std::string_view text = module.file->text();
    const std::string before = place > 0 && text[place - 1] != '\n' ? "\n" : "";
    if (hasImports) {
        return before + "import " + name + ";\n";
    }
    return (place > 0 ? before + "\n" : "") + "import " + name + ";\n" + (text.substr(place).starts_with("\n") ? "" : "\n");
}

json::Value Answers::suggestions(const std::string& path, EditorPosition position) {
    const std::optional<std::string> text = workspace.textOf(path);
    if (!text) {
        return nullptr;
    }
    const SourceFile file(path, *text);
    const uint32_t cursor = workspace.offsetOf(file, position);
    uint32_t begin = cursor;
    while (begin > 0 && isPartOfName((*text)[begin - 1])) {
        --begin;
    }
    uint32_t end = cursor;
    while (end < text->size() && isPartOfName((*text)[end])) {
        ++end;
    }
    json::Array items;
    const auto answer = [&] { return json::Object{{"isIncomplete", false}, {"items", std::move(items)}}; };
    if (begin < text->size() && llvm::isDigit((*text)[begin]) && begin < cursor) {
        return answer();
    }

    // Imports and attributes are only words.
    const std::string_view before = std::string_view(*text).substr(0, begin);
    const std::string_view line = before.substr(before.rfind('\n') + 1);
    const std::string_view start = line.substr(std::min(line.find_first_not_of(' '), line.size()));
    if (start.ends_with('@')) {
        for (const auto& [name, about] : attributes) {
            items.push_back(json::Object{{"label", std::string(name)}, {"kind", 14}, {"detail", std::string(about)}});
        }
        return answer();
    }
    const std::string_view imported = start.starts_with("pub ") ? start.substr(4) : start;
    if (imported.starts_with("import ") && !imported.contains(" as ") && !imported.contains('"')) {
        const std::string_view written = imported.substr(imported.find_last_of(' ') + 1);
        std::set<std::string> names;
        for (const std::string& name : workspace.importableModules(path)) {
            if (name.starts_with(written)) {
                names.insert(name.substr(written.size(), name.find('.', written.size()) - written.size()));
            }
        }
        for (const std::string& name : names) {
            items.push_back(json::Object{{"label", name}, {"kind", 9}});
        }
        return answer();
    }

    // The checker tells what fits a name that is written here. What follows it
    // may be missing yet, so there are a few ways to complete the line.
    constexpr std::string_view placeholder = "crucioName";
    const size_t lineEnd = std::min(text->find('\n', end), text->size());
    const bool isLast = std::string_view(*text).substr(end, lineEnd - end).find_first_not_of(" \r") == std::string_view::npos;
    std::shared_ptr<const View> view;
    for (const std::string_view rest : isLast ? std::vector<std::string_view>{"();", " crucioOther;", "", " = 0"} : std::vector<std::string_view>{"", " = 0"}) {
        const std::string changed = text->substr(0, begin) + std::string(placeholder) + std::string(rest) + text->substr(end);
        view = workspace.tryText(path, changed, begin);
        if (view != nullptr && view->index.suggestions.place != Suggestions::Place::Nowhere) {
            break;
        }
    }
    if (view == nullptr) {
        return answer();
    }
    const Suggestions& found = view->index.suggestions;
    const Module* const module = workspace.moduleAt(*view, path);
    suggested = {view, found.items};
    if (found.header != nullptr) {
        for (std::string& name : view->analysis.headers->list(*found.header)) {
            if (!name.starts_with("__") || (*text)[begin] == '_') {
                suggested.items.push_back({.kind = NameKind::Global, .name = std::move(name), .module = found.header});
            }
        }
    }
    const bool isAfterDot = begin > 0 && (*text)[begin - 1] == '.';
    const bool isCalled = end < text->size() && (*text)[end] == '(';
    std::set<std::string> seen;
    for (size_t i = 0; i < suggested.items.size(); ++i) {
        const Definition& item = suggested.items[i];
        if (item.name.empty() || item.name.starts_with(placeholder) || item.name == "crucioOther" || !seen.insert(item.name).second) {
            continue;
        }
        const bool isType = item.kind == NameKind::Type || item.kind == NameKind::TypeParameter || item.kind == NameKind::Module;
        if (found.place == Suggestions::Place::Type && !isType) {
            continue;
        }
        json::Object made{{"label", item.name}, {"kind", suggestionKind(item)}, {"data", static_cast<int64_t>(i)}};
        const bool isValue = item.kind != NameKind::Type && item.kind != NameKind::Module && item.kind != NameKind::Function && item.kind != NameKind::Method;
        if (item.type != nullptr && isValue && !item.type->isError()) {
            made["detail"] = json::fixUTF8(toString(item.type));
        }
        if (const Function* function = item.function; function != nullptr && function->declaration != nullptr && !isCalled) {
            const auto isWritten = [](const Parameter& parameter) { return parameter.kind == Parameter::Kind::Normal && parameter.defaultValue == nullptr; };
            const bool needsMore = std::ranges::any_of(function->declaration->parameters, isWritten);
            made["insertTextFormat"] = 2;
            made["insertText"] = item.name + (needsMore ? "($0)" : "()");
            if (needsMore) {
                made["command"] = json::Object{{"title", "Parameters"}, {"command", "editor.action.triggerParameterHints"}};
            }
        }
        if (found.place == Suggestions::Place::Field) {
            made["insertText"] = item.name + " = ";
        }
        // What is close to the cursor, and what fits, comes first.
        const bool fits = found.wanted != nullptr && item.type != nullptr &&
                          (item.type == found.wanted || (item.type->isCallable() && item.type->element == found.wanted));
        const bool isLocal = item.kind == NameKind::Local || item.kind == NameKind::Parameter || item.kind == NameKind::Field;
        const bool isOwn = item.module == module;
        made["sortText"] = std::format("{}{}", fits ? 0 : isLocal ? 1 : isOwn ? 2 : 3, item.name);
        items.push_back(std::move(made));
    }
    if (isAfterDot || found.place == Suggestions::Place::Member || found.place == Suggestions::Place::Field) {
        return answer();
    }

    const auto addSnippet = [&](const Snippet& snippet) {
        json::Object made{{"label", std::string(snippet.name)}, {"kind", 14}, {"sortText", std::format("4{}", snippet.name)}};
        if (!snippet.code.empty()) {
            made["insertTextFormat"] = 2;
            made["insertText"] = std::string(snippet.code);
        }
        items.push_back(std::move(made));
    };
    if (found.place == Suggestions::Place::Nowhere) {
        // Between declarations no name is wanted yet, but inside of a text or a comment nothing is.
        const SourceFile now(path, *text);
        Diagnostics ignored;
        const TokenList tokens = lex(now, ignored);
        const auto isAround = [&](SourceRange range) { return range.begin < begin && begin < range.end; };
        const bool isText = std::ranges::any_of(tokens.comments, [&](SourceRange range) { return range.begin < begin && begin <= range.end; }) ||
                            std::ranges::any_of(tokens.tokens, [&](const Token& token) { return isAround(token.range); });
        if (isText) {
            return answer();
        }
    }
    const bool startsLine = start.empty();
    if (line.empty()) {
        std::ranges::for_each(outside, addSnippet);
    } else if (found.place == Suggestions::Place::Value) {
        std::ranges::for_each(inFunctions, addSnippet);
        for (const std::string_view name : builtinNames) {
            suggested.items.push_back({.kind = NameKind::Builtin, .name = std::string(name)});
            items.push_back(json::Object{{"label", std::string(name)}, {"kind", 3}, {"sortText", std::format("5{}", name)}, {"data", static_cast<int64_t>(suggested.items.size() - 1)}});
        }
    }
    if (found.place == Suggestions::Place::Type || startsLine || start.ends_with('<') || start == "pub ") {
        for (const std::string_view name : typeNames) {
            suggested.items.push_back({.kind = NameKind::Type, .name = std::string(name), .type = view->analysis.program.types.find(name)});
            items.push_back(json::Object{{"label", std::string(name)}, {"kind", 22}, {"sortText", std::format("4{}", name)}, {"data", static_cast<int64_t>(suggested.items.size() - 1)}});
        }
    }
    // Modules that are not imported yet.
    if (module != nullptr && found.place != Suggestions::Place::Nowhere) {
        const uint32_t place = placeForImport(*module);
        for (const std::string& name : place <= begin ? workspace.importableModules(path) : std::vector<std::string>()) {
            const std::string shortName = name.substr(name.rfind('.') + 1);
            if (seen.insert(shortName).second) {
                const json::Object here = positionToJson(workspace.positionOf(file, place));
                json::Array edits{json::Object{{"range", json::Object{{"start", json::Object(here)}, {"end", json::Object(here)}}},
                                               {"newText", textForImport(*module, name)}}};
                items.push_back(json::Object{{"label", shortName}, {"kind", 9}, {"detail", "import " + name}, {"sortText", "6" + shortName},
                                             {"additionalTextEdits", std::move(edits)}});
            }
        }
    }
    return answer();
}

json::Value Answers::details(json::Object item) {
    const std::optional<int64_t> index = item.getInteger("data");
    if (suggested.view != nullptr && index && *index >= 0 && static_cast<size_t>(*index) < suggested.items.size()) {
        const Definition& definition = suggested.items[static_cast<size_t>(*index)];
        if (item.getString("label") == llvm::StringRef(definition.name)) {
            item["documentation"] = json::Object{{"kind", "markdown"}, {"value", json::fixUTF8(describe(*suggested.view, definition).text)}};
        }
    }
    return item;
}

} // namespace crucio
