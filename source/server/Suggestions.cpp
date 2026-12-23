#include "server/Answers.h"
#include "server/Keywords.h"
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

/// What the compiler brings along, and what follows the name. `Type` becomes the
/// type that is wanted where it is written, if that is known.
constexpr std::pair<std::string_view, std::string_view> builtins[] = {
    {"cast", "<${1:Type}>(${2:value})$0"},
    {"truncate", "<${1:Type}>(${2:value})$0"},
    {"bitCast", "<${1:Type}>(${2:value})$0"},
    {"sizeOf", "<${1:Type}>()$0"},
    {"alignOf", "<${1:Type}>()$0"},
    {"typeInfo", "<${1:Type}>()$0"},
    {"typeName", "<${1:Type}>()$0"},
    {"embed", "(\"${1:path}\")$0"},
    {"compileError", "(\"${1:message}\")$0"},
    {"uninitialized", "<${1:Type}>()$0"},
    {"offset", "(${1:pointer}, ${2:count})$0"},
    {"sliceFrom", "(${1:pointer}, ${2:length})$0"},
    {"volatileRead", "(${1:pointer})$0"},
    {"volatileWrite", "(${1:pointer}, ${2:value})$0"},
    {"expect", "(${1:condition})$0"},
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

/// Characters that the name before the cursor consists of.
bool isPartOfName(char c) { return llvm::isAlnum(c) || c == '_'; }

/// Places for these type arguments, such as `<${1:Key}, ${2:Value}>`.
std::string placesFor(const std::vector<std::string_view>& names) {
    std::string places;
    for (size_t i = 0; i < names.size(); ++i) {
        places += std::format("{}${{{}:{}}}", i == 0 ? "" : ", ", i + 1, names[i]);
    }
    return places.empty() ? places : "<" + places + ">";
}

/// The type arguments that a call has to write, because no parameter tells them.
std::vector<std::string_view> neededArguments(const Function& function) {
    std::vector<std::string_view> needed;
    if (!function.isTemplate || function.module == nullptr) {
        return needed;
    }
    const std::vector<Token>& tokens = function.module->tree.source.tokens;
    for (const GenericParameter& generic : function.declaration->generics) {
        const auto tells = [&](const Parameter& parameter) {
            for (uint32_t i = parameter.type != nullptr ? parameter.type->firstToken : 0; parameter.type != nullptr && i < parameter.type->endToken; ++i) {
                const SourceRange range = tokens[i].range;
                if (function.module->file->text().substr(range.begin, range.end - range.begin) == generic.name.text) {
                    return true;
                }
            }
            return false;
        };
        if (std::ranges::none_of(function.declaration->parameters, tells)) {
            needed.push_back(generic.name.text);
        }
    }
    // They are written from the first one on.
    if (!needed.empty()) {
        needed.clear();
        for (const GenericParameter& generic : function.declaration->generics) {
            needed.push_back(generic.name.text);
        }
    }
    return needed;
}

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
            items.push_back(json::Object{{"label", name}, {"kind", 9}, {"sortText", (name == "std" ? "0" : "1") + name}});
        }
        if (written.empty() && !imported.contains('.')) {
            items.push_back(json::Object{{"label", "c \"header.h\""}, {"kind", 14}, {"sortText", "0"}, {"detail", "a C header"}, {"insertTextFormat", 2},
                                         {"insertText", "c \"${1:header.h}\" as ${2:name};"}});
        }
        return answer();
    }

    const SourceFile now(path, *text);
    Diagnostics ignored;
    const TokenList tokens = lex(now, ignored);
    if (std::ranges::any_of(tokens.comments, [&](SourceRange range) { return range.begin < begin && begin <= range.end; })) {
        return answer();
    }
    // Values can stand inside of a text, such as "{name}".
    const bool isInText = std::ranges::any_of(tokens.tokens, [&](const Token& token) { return token.range.begin < begin && begin < token.range.end; });
    const KeywordsHere here = isInText ? KeywordsHere{} : keywordsAt(*text, tokens, begin);
    const auto addKeywords = [&] {
        for (size_t i = 0; i < here.keywords.size(); ++i) {
            const Keyword& keyword = here.keywords[i];
            if (keyword.name == "main" && text->contains(" main(")) {
                continue;
            }
            json::Object made{{"label", std::string(keyword.name)}, {"kind", 14}, {"sortText", std::format("{}{:02}", here.prefersKeywords ? 1 : 3, i)}};
            if (!keyword.about.empty()) {
                made["detail"] = std::string(keyword.about);
            }
            if (!keyword.code.empty()) {
                made["insertTextFormat"] = 2;
                made["insertText"] = std::string(keyword.code);
            }
            items.push_back(std::move(made));
        }
    };
    if (here.isNewName) {
        addKeywords();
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
        addKeywords();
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
    // The values of an enum that is wanted here.
    const Type* wanted = found.wanted != nullptr && found.wanted->is(TypeKind::Optional) ? found.wanted->element : found.wanted;
    const bool wantsVariant = found.place == Suggestions::Place::Value && wanted != nullptr && wanted->is(TypeKind::Enum);
    for (size_t i = 0; wantsVariant && i < wanted->enumeration->variants.size(); ++i) {
        const Variant& variant = wanted->enumeration->variants[i];
        json::Object made{{"label", std::format(".{}", variant.name)}, {"kind", 20}, {"sortText", std::format("0{:04}", i)}};
        const char* const ending = here.isPattern ? " => $0," : "$0";
        made["insertTextFormat"] = 2;
        made["insertText"] = std::format(".{}{}{}", variant.name, variant.payload.empty() ? "" : "(${1:value})", ending);
        items.push_back(std::move(made));
    }
    if (here.isPattern && wantsVariant) {
        addKeywords();
        return answer();
    }
    const bool isAfterDot = begin > 0 && (*text)[begin - 1] == '.';
    const bool isCalled = end < text->size() && (*text)[end] == '(';
    const bool hasArguments = end < text->size() && (*text)[end] == '<';
    std::set<std::string> seen;
    // Fields that have their value already.
    if (found.place == Suggestions::Place::Field) {
        int depth = 0;
        for (size_t i = tokens.tokens.size(); i-- > 0;) {
            const Token& token = tokens.tokens[i];
            if (token.range.end > begin) {
                continue;
            }
            const bool isClosed = token.kind == TokenKind::RightBrace || token.kind == TokenKind::RightParen || token.kind == TokenKind::RightBracket;
            const bool isOpened = token.kind == TokenKind::LeftBrace || token.kind == TokenKind::LeftParen || token.kind == TokenKind::LeftBracket;
            depth += isClosed ? 1 : isOpened ? -1 : 0;
            if (depth < 0) {
                break;
            }
            if (depth == 0 && token.kind == TokenKind::Name && tokens.tokens[i + 1].kind == TokenKind::Assign) {
                seen.emplace(text->substr(token.range.begin, token.range.end - token.range.begin));
            }
        }
    }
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
        if (const Function* function = item.function; function != nullptr && function->declaration != nullptr && !isCalled && !hasArguments) {
            const auto isWritten = [](const Parameter& parameter) { return parameter.kind == Parameter::Kind::Normal && parameter.defaultValue == nullptr; };
            const bool needsMore = std::ranges::any_of(function->declaration->parameters, isWritten);
            made["insertTextFormat"] = 2;
            const std::string places = placesFor(neededArguments(*function));
            made["insertText"] = item.name + places + (!needsMore ? (places.empty() ? "()" : "()$0") : "($0)");
            if (needsMore) {
                made["command"] = json::Object{{"title", "Parameters"}, {"command", "editor.action.triggerParameterHints"}};
            }
        }
        if (!item.generics.empty() && !hasArguments) {
            std::vector<std::string_view> names;
            for (const GenericParameter& generic : item.generics) {
                names.push_back(generic.name.text);
            }
            made["insertTextFormat"] = 2;
            made["insertText"] = item.name + placesFor(names) + "$0";
        }
        if (found.place == Suggestions::Place::Field) {
            made["insertText"] = item.name + " = ";
        }
        // What is close to the cursor, and what fits, comes first.
        const bool fits = found.wanted != nullptr && item.type != nullptr &&
                          (item.type == found.wanted || (item.type->isCallable() && item.type->element == found.wanted));
        const bool isLocal = item.kind == NameKind::Local || item.kind == NameKind::Parameter || item.kind == NameKind::Field;
        const bool isOwn = item.module == module;
        const bool isImported = item.kind == NameKind::Module || item.kind == NameKind::TypeParameter; // The rest is always there, and rarely meant.
        made["sortText"] = std::format("{}{}", fits ? 0 : isLocal ? 1 : isOwn ? 2 : isImported ? 4 : 7, item.name);
        items.push_back(std::move(made));
    }
    if (isAfterDot || found.place == Suggestions::Place::Member || found.place == Suggestions::Place::Field) {
        return answer();
    }

    if (isInText && found.place == Suggestions::Place::Nowhere) {
        return answer();
    }
    addKeywords();
    if (found.place == Suggestions::Place::Value && !here.isPattern) {
        for (const auto& [name, code] : builtins) {
            suggested.items.push_back({.kind = NameKind::Builtin, .name = std::string(name)});
            json::Object made{{"label", std::string(name)}, {"kind", 3}, {"sortText", std::format("6{}", name)}, {"data", static_cast<int64_t>(suggested.items.size() - 1)}};
            if (!isCalled && !hasArguments) {
                std::string places(code);
                const size_t type = places.find("Type");
                const bool isConversion = name == "cast" || name == "truncate" || name == "bitCast" || name == "uninitialized";
                if (isConversion && found.wanted != nullptr && !found.wanted->isError() && !found.wanted->is(TypeKind::Void)) {
                    places.replace(type, 4, json::fixUTF8(toString(found.wanted)));
                }
                made["insertTextFormat"] = 2;
                made["insertText"] = std::string(name) + places;
            }
            items.push_back(std::move(made));
        }
    }
    if (found.place == Suggestions::Place::Type || here.wantsTypes || start.ends_with('<')) {
        for (const std::string_view name : typeNames) {
            suggested.items.push_back({.kind = NameKind::Type, .name = std::string(name), .type = view->analysis.program.types.find(name)});
            json::Object made{{"label", std::string(name)}, {"kind", 22}, {"sortText", std::format("5{}", name)}, {"data", static_cast<int64_t>(suggested.items.size() - 1)}};
            if (name == "vector" && !hasArguments) {
                made["insertTextFormat"] = 2;
                made["insertText"] = "vector<${1:float32}, ${2:4}>$0";
            }
            items.push_back(std::move(made));
        }
    }
    // Modules that are not imported yet.
    if (module != nullptr && found.place != Suggestions::Place::Nowhere) {
        const uint32_t place = placeForImport(*module);
        for (const std::string& name : place <= begin ? workspace.importableModules(path) : std::vector<std::string>()) {
            const std::string shortName = name.substr(name.rfind('.') + 1);
            if (seen.insert(shortName).second) {
                const json::Object there = positionToJson(workspace.positionOf(file, place));
                json::Array edits{json::Object{{"range", json::Object{{"start", json::Object(there)}, {"end", json::Object(there)}}},
                                               {"newText", textForImport(*module, name)}}};
                items.push_back(json::Object{{"label", shortName}, {"kind", 9}, {"detail", "import " + name}, {"sortText", "8" + shortName},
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
