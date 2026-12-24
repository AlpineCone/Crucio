#include "server/Answers.h"

#include "syntax/Comments.h"
#include "syntax/Declarations.h"
#include "syntax/Format.h"
#include "syntax/Walk.h"
#include "text/Markdown.h"

#include <llvm/ADT/StringExtras.h>

#include <algorithm>
#include <format>
#include <set>

namespace crucio {

namespace json = llvm::json;

std::string addressOf(const std::string& path) {
    std::string result = path.starts_with('/') ? "file://" : "file:///";
    for (const char c : path) {
        if (llvm::isAlnum(c) || std::string_view("/-._~:").contains(c)) {
            result += c;
        } else {
            result += std::format("%{:02X}", static_cast<unsigned char>(c));
        }
    }
    return result;
}

std::string pathOfAddress(const std::string& address) {
    std::string path;
    std::string_view rest = address;
    const bool isFile = rest.starts_with("file://");
    rest.remove_prefix(isFile ? 7 : 0);
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '%' && i + 2 < rest.size() && llvm::isHexDigit(rest[i + 1]) && llvm::isHexDigit(rest[i + 2])) {
            path += static_cast<char>(llvm::hexFromNibbles(rest[i + 1], rest[i + 2]));
            i += 2;
        } else {
            path += rest[i];
        }
    }
    // Windows: `/c:/folder`
    if (isFile && path.size() > 2 && path[0] == '/' && llvm::isAlpha(path[1]) && path[2] == ':') {
        path = path.substr(1);
        path[0] = llvm::toUpper(path[0]);
    }
    return std::filesystem::path(path).lexically_normal().generic_string();
}

json::Object positionToJson(EditorPosition position) {
    return json::Object{{"line", position.line}, {"character", position.column}};
}

std::string textOf(const SyntaxTree& tree, uint32_t firstToken, uint32_t endToken) {
    if (endToken <= firstToken) {
        return {};
    }
    const auto& tokens = tree.source.tokens;
    return std::string(tree.file->text({tokens[firstToken].range.begin, tokens[endToken - 1].range.end}));
}

std::string withoutIndentation(const std::string& text, uint32_t columns) {
    std::string result;
    for (size_t i = 0; i < text.size(); ++i) {
        result += text[i];
        if (text[i] == '\n') {
            for (uint32_t skipped = 0; skipped < columns && i + 1 < text.size() && text[i + 1] == ' '; ++skipped) {
                ++i;
            }
        }
    }
    return result;
}

const TypeInfo* infoOf(const Type* type) {
    while (type != nullptr) {
        switch (type->kind) {
        case TypeKind::Struct: return type->structure;
        case TypeKind::Enum: return type->enumeration;
        case TypeKind::Interface:
        case TypeKind::InterfacePointer:
        case TypeKind::Parameter: return type->info;
        default: type = type->element; break;
        }
    }
    return nullptr;
}

const Name* nameOfOrigin(const TypeInfo& info, Name& storage) {
    if (info.origin == nullptr || info.module == nullptr) {
        return nullptr;
    }
    storage = nameOf(info.origin);
    return storage ? &storage : nullptr;
}

json::Object markdown(const std::string& text) { return json::Object{{"kind", "markdown"}, {"value", json::fixUTF8(text)}}; }

namespace {

const Definition* definitionAt(const View& view, const Module* module, uint32_t offset) {
    const NameUse* use = view.index.find(module, offset);
    return use != nullptr ? use->definition : nullptr;
}

} // namespace

// ------------------------------------------------------------ places

Answers::Place Answers::find(const std::string& path, EditorPosition position) {
    Place place;
    place.view = workspace.viewOf(path);
    if (place.view == nullptr) {
        return place;
    }
    place.module = workspace.moduleAt(*place.view, path);
    if (place.module == nullptr) {
        return place;
    }
    place.use = place.view->index.find(place.module, workspace.offsetOf(*place.module->file, position));
    place.definition = place.use != nullptr ? place.use->definition : nullptr;
    return place;
}

json::Value Answers::rangeOf(const Module& module, SourceRange range) const {
    return json::Object{{"start", positionToJson(workspace.positionOf(*module.file, range.begin))},
                        {"end", positionToJson(workspace.positionOf(*module.file, range.end))}};
}

json::Value Answers::locationOf(const Module& module, SourceRange range) {
    return json::Object{{"uri", addressOf(workspace.pathOf(module))}, {"range", rangeOf(module, range)}};
}

std::optional<Headers::Description> Answers::describeInC(const View& view, const Definition& definition) {
    if (definition.module == nullptr || !definition.module->isHeader) {
        return std::nullopt;
    }
    return view.analysis.headers->describe(*definition.module, definition.name);
}

json::Value Answers::locationOf(const View& view, const Definition& definition) {
    const auto inHeader = [](const std::string& path, LineColumn place) -> json::Value {
        std::error_code failure;
        if (!std::filesystem::is_regular_file(path, failure)) {
            return nullptr; // One that exists only inside of the compiler.
        }
        const EditorPosition position{place.line - 1, place.column - 1};
        return json::Object{{"uri", addressOf(path)}, {"range", json::Object{{"start", positionToJson(position)}, {"end", positionToJson(position)}}}};
    };
    if (definition.kind == NameKind::Module && definition.target != nullptr) {
        return definition.target->isHeader ? inHeader(definition.target->headerPath, {}) : locationOf(*definition.target, {});
    }
    if (const auto known = describeInC(view, definition)) {
        return inHeader(known->path, known->place);
    }
    if (definition.module == nullptr || definition.module->file == nullptr) {
        return nullptr;
    }
    return locationOf(*definition.module, definition.range);
}

json::Value Answers::definition(const std::string& path, EditorPosition position) {
    const Place place = find(path, position);
    return place.definition != nullptr ? locationOf(*place.view, *place.definition) : json::Value(nullptr);
}

json::Value Answers::typeDefinition(const std::string& path, EditorPosition position) {
    const Place place = find(path, position);
    const TypeInfo* info = place.definition != nullptr ? infoOf(place.definition->type) : nullptr;
    Name storage;
    const Name* name = info != nullptr ? nameOfOrigin(*info, storage) : nullptr;
    return name != nullptr ? locationOf(*info->module, info->module->tree.source.tokens[name->token].range) : json::Value(nullptr);
}

std::vector<const Definition*> Answers::family(const View& view, const Definition* definition) {
    std::vector<const Definition*> result{definition};
    for (size_t i = 0; i < result.size(); ++i) {
        for (const auto& [method, wanted] : view.index.related) {
            const Definition* other = method == result[i] ? wanted : wanted == result[i] ? method : nullptr;
            if (other != nullptr && !std::ranges::contains(result, other)) {
                result.push_back(other);
            }
        }
    }
    return result;
}

json::Value Answers::implementations(const std::string& path, EditorPosition position) {
    const Place place = find(path, position);
    if (place.definition == nullptr) {
        return nullptr;
    }
    json::Array result;
    for (const auto& [method, wanted] : place.view->index.related) {
        if (wanted == place.definition) {
            result.push_back(locationOf(*place.view, *method));
        }
    }
    const Type* type = place.definition->type;
    if (place.definition->kind == NameKind::Type && type != nullptr && type->is(TypeKind::Interface)) {
        std::set<const Node*> seen;
        const auto add = [&](const TypeInfo& info) {
            const bool fits = std::ranges::any_of(info.interfaces, [&](const TypeInfo* each) { return each->origin == type->info->origin; });
            Name storage;
            if (const Name* name = nameOfOrigin(info, storage); fits && name != nullptr && seen.insert(info.origin).second) {
                result.push_back(locationOf(*info.module, info.module->tree.source.tokens[name->token].range));
            }
        };
        std::ranges::for_each(place.view->analysis.program.structs, add);
        std::ranges::for_each(place.view->analysis.program.enums, add);
    }
    return result;
}

std::vector<std::pair<const Module*, SourceRange>> Answers::usesOf(const View& view, const std::vector<const Definition*>& definitions) const {
    std::vector<std::pair<const Module*, SourceRange>> result;
    for (const auto& [module, names] : view.index.uses) {
        if (module->file == nullptr || module->file->path() == view.made) {
            continue;
        }
        for (const auto& [offset, use] : names) {
            if (std::ranges::contains(definitions, use.definition)) {
                result.emplace_back(module, use.range);
            }
        }
    }
    return result;
}

std::vector<Answers::Use> Answers::usesEverywhere(const Place& place) {
    std::vector<Use> result;
    std::set<std::pair<std::string, uint32_t>> seen;
    // Every project has its own idea of a definition, but it is always at the same place.
    std::vector<std::pair<std::string, uint32_t>> known;
    const auto add = [&](const std::shared_ptr<const View>& view, const std::vector<const Definition*>& definitions) {
        for (const Definition* each : definitions) {
            if (each->module != nullptr && each->module->file != nullptr) {
                if (std::pair key(each->module->file->path(), each->range.begin); !std::ranges::contains(known, key)) {
                    known.push_back(std::move(key));
                }
            }
        }
        for (const auto& [module, range] : usesOf(*view, definitions)) {
            if (seen.emplace(module->file->path(), range.begin).second) {
                const bool isDeclaration = std::ranges::any_of(definitions, [&](const Definition* each) { return each->module == module && each->range.begin == range.begin; });
                result.push_back({view, module, range, isDeclaration});
            }
        }
    };
    add(place.view, family(*place.view, place.definition));
    for (const std::shared_ptr<const View>& view : workspace.allViews()) {
        if (view == place.view) {
            continue;
        }
        std::vector<const Definition*> definitions;
        for (const auto& [path, offset] : known) {
            const Module* module = view->find(path);
            const NameUse* use = module != nullptr ? view->index.find(module, offset) : nullptr;
            if (use == nullptr || use->definition->module != module || use->definition->range.begin != offset) {
                continue;
            }
            for (const Definition* each : family(*view, use->definition)) {
                if (!std::ranges::contains(definitions, each)) {
                    definitions.push_back(each);
                }
            }
        }
        add(view, definitions);
    }
    return result;
}

json::Value Answers::references(const std::string& path, EditorPosition position, bool withDeclaration) {
    const Place place = find(path, position);
    if (place.definition == nullptr) {
        return nullptr;
    }
    json::Array result;
    for (const Use& use : usesEverywhere(place)) {
        if (withDeclaration || !use.isDeclaration) {
            result.push_back(locationOf(*use.module, use.range));
        }
    }
    return result;
}

json::Value Answers::highlights(const std::string& path, EditorPosition position) {
    const Place place = find(path, position);
    if (place.definition == nullptr) {
        return nullptr;
    }
    json::Array result;
    for (const auto& [module, range] : usesOf(*place.view, {place.definition})) {
        if (module == place.module) {
            result.push_back(json::Object{{"range", rangeOf(*module, range)}});
        }
    }
    return result;
}

// ------------------------------------------------------------ rename

json::Value Answers::prepareRename(const std::string& path, EditorPosition position) {
    const Place place = find(path, position);
    if (place.definition == nullptr || place.module->file->text(place.use->range) != place.definition->name || place.definition->name == "self") {
        return nullptr;
    }
    for (const Definition* each : family(*place.view, place.definition)) {
        if (each->module == nullptr || each->kind == NameKind::Module || !workspace.canChange(*place.view, *each->module)) {
            return nullptr;
        }
    }
    return json::Object{{"range", rangeOf(*place.module, place.use->range)}, {"placeholder", place.definition->name}};
}

json::Value Answers::rename(const std::string& path, EditorPosition position, const std::string& name, std::string& problem) {
    if (prepareRename(path, position).getAsObject() == nullptr) {
        problem = "this name cannot be changed";
        return nullptr;
    }
    const bool isName = !name.empty() && !llvm::isDigit(name[0]) && name != "_" && keywordKind(name) == TokenKind::Name &&
                        std::ranges::all_of(name, [](char c) { return llvm::isAlnum(c) || c == '_'; });
    if (!isName) {
        problem = std::format("'{}' cannot be a name", name);
        return nullptr;
    }
    const Place place = find(path, position);
    const std::string& old = place.definition->name;
    std::map<std::string, std::string> texts;
    std::map<std::string, json::Array> edits;
    std::vector<Use> uses = usesEverywhere(place);
    std::ranges::sort(uses, [](const Use& a, const Use& b) { return a.range.begin > b.range.begin; });
    std::vector<std::shared_ptr<const View>> changed;
    for (const auto& [view, module, range, isDeclaration] : uses) {
        if (module->file->text(range) != old) {
            continue; // `Self`, or another name for it.
        }
        if (!workspace.canChange(*view, *module)) {
            problem = std::format("'{}' uses this name, and is not a part of an open project", module->name);
            return nullptr;
        }
        if (!std::ranges::contains(changed, view)) {
            changed.push_back(view);
        }
        const std::string file = workspace.pathOf(*module);
        std::string& text = texts.try_emplace(file, module->file->text()).first->second;
        text.replace(range.begin, range.end - range.begin, name);
        edits[file].push_back(json::Object{{"range", rangeOf(*module, range)}, {"newText", name}});
    }
    // The new name may have another meaning somewhere, and then there are more errors.
    const auto errorsOf = [](const View& view) {
        std::multiset<std::string> result;
        for (const Module& module : view.analysis.set.modules) {
            for (const Diagnostic& each : module.diagnostics.all()) {
                if (each.severity == Severity::Error && module.file->path() != view.made) {
                    result.insert(std::format("line {} of '{}' has an error: {}", module.file->lineColumn(each.range.begin).line, module.name, each.message));
                }
            }
        }
        return result;
    };
    for (const std::shared_ptr<const View>& view : changed) {
        const std::shared_ptr<const View> after = workspace.tryTexts(*view, texts);
        const std::multiset<std::string> known = errorsOf(*view);
        const std::multiset<std::string> now = after != nullptr ? errorsOf(*after) : known;
        if (now.size() > known.size()) {
            const auto added = std::ranges::find_if(now, [&](const std::string& each) { return !known.contains(each); });
            problem = "with that name, " + (added != now.end() ? *added : *now.begin());
            return nullptr;
        }
    }
    json::Object changes;
    for (auto& [file, list] : edits) {
        changes[addressOf(file)] = std::move(list);
    }
    return json::Object{{"changes", std::move(changes)}};
}

// ------------------------------------------------------------ calls

json::Value Answers::signature(const std::string& path, EditorPosition position) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    const uint32_t offset = workspace.offsetOf(*module->file, position);
    // Unfinished code has no good tree, but its brackets tell enough.
    const auto& tokens = module->tree.source.tokens;
    size_t at = 0;
    while (at < tokens.size() && tokens[at].kind != TokenKind::EndOfFile && tokens[at].range.begin < offset) {
        ++at;
    }
    int depth = 0;
    uint32_t argument = 0;
    while (at-- > 0) {
        const TokenKind kind = tokens[at].kind;
        if (kind == TokenKind::RightParen || kind == TokenKind::RightBracket || kind == TokenKind::RightBrace) {
            ++depth;
        } else if (kind == TokenKind::LeftParen && depth == 0) {
            break;
        } else if (kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket || kind == TokenKind::LeftBrace) {
            if (--depth < 0) {
                return nullptr;
            }
        } else if (kind == TokenKind::Semicolon && depth == 0) {
            return nullptr;
        } else if (kind == TokenKind::Comma && depth == 0) {
            ++argument;
        }
    }
    if (at == 0 || at >= tokens.size()) {
        return nullptr;
    }
    --at;
    for (int angles = 0; tokens[at].kind == TokenKind::Greater || angles > 0; --at) {
        angles += tokens[at].kind == TokenKind::Greater ? 1 : tokens[at].kind == TokenKind::Less ? -1 : 0;
        if (at == 0 || tokens[at].kind == TokenKind::Semicolon) {
            return nullptr;
        }
    }
    const Definition* definition = definitionAt(*view, module, tokens[at].range.begin);
    if (definition == nullptr || tokens[at].range.begin == definition->range.begin) {
        return nullptr;
    }
    std::vector<std::string> parameters;
    std::string label = definition->name + "(";
    std::string result;
    const Node* node = definition->module != nullptr && definition->module->file != nullptr
                           ? findDeclaration(definition->module->tree, definition->range.begin) : nullptr;
    const auto addAll = [&](const SyntaxTree& tree, List<Parameter> list) {
        for (const Parameter& parameter : list) {
            if (parameter.kind == Parameter::Kind::Variadic) {
                parameters.emplace_back("...");
            } else if (parameter.kind == Parameter::Kind::Normal) {
                std::string text = textOf(tree, parameter.type->firstToken, parameter.name ? parameter.name.token + 1 : parameter.type->endToken);
                if (parameter.defaultValue != nullptr) {
                    text += " = " + textOf(tree, parameter.defaultValue->firstToken, parameter.defaultValue->endToken);
                }
                parameters.push_back(std::move(text));
            }
        }
    };
    if (const auto* function = as<FunctionDecl>(node)) {
        addAll(definition->module->tree, function->parameters);
        result = textOf(definition->module->tree, function->result->firstToken, function->result->endToken) + " ";
    } else if (const auto* variant = as<VariantDecl>(node)) {
        addAll(definition->module->tree, variant->payload);
    } else if (definition->function != nullptr) {
        for (const Local* each : definition->function->parameters) {
            parameters.push_back(toString(each->type) + (each->name.empty() ? "" : " " + std::string(each->name)));
        }
        if (definition->function->isVariadic) {
            parameters.emplace_back("...");
        }
        result = toString(definition->function->result) + " ";
    } else if (definition->type != nullptr && definition->type->isCallable()) {
        for (const Type* each : definition->type->parameters) {
            parameters.push_back(toString(each));
        }
        result = toString(definition->type->element) + " ";
    } else {
        return nullptr;
    }
    label = result + label;
    json::Array places;
    for (size_t i = 0; i < parameters.size(); ++i) {
        label += i > 0 ? ", " : "";
        // The text itself would be ambiguous.
        const auto length = [&](const std::string& text) { return static_cast<int64_t>(workspace.countsInBytes ? text.size() : json::fixUTF8(text).size()); };
        const int64_t begin = length(label);
        label += parameters[i];
        places.push_back(json::Object{{"label", json::Array{begin, length(label)}}});
    }
    label += ")";
    json::Object signature{{"label", json::fixUTF8(label)}, {"parameters", std::move(places)}};
    Explanation ignored;
    if (const std::string documentation = documentationOf(*view, *definition, ignored); !documentation.empty()) {
        signature["documentation"] = markdown(documentation);
    }
    return json::Object{{"signatures", json::Array{std::move(signature)}}, {"activeSignature", 0}, {"activeParameter", argument}};
}

// ------------------------------------------------------------ the shape of a file

namespace {

/// The numbers that the protocol gives to kinds of symbols.
int symbolKind(const Node* node, bool isMember) {
    switch (node->kind) {
    case NodeKind::FunctionDecl: return isMember ? 6 : 12;
    case NodeKind::StructDecl: return 23;
    case NodeKind::EnumDecl: return 10;
    case NodeKind::InterfaceDecl: return 11;
    case NodeKind::FieldDecl: return 8;
    case NodeKind::VariantDecl: return 22;
    case NodeKind::GlobalDecl: return as<GlobalDecl>(node)->isMutable ? 13 : 14;
    case NodeKind::AliasDecl: return 26;
    default: return 12;
    }
}

/// Everything with a name in a file, also inside of `extern "C"`.
void forEachItem(const SyntaxTree& tree, const std::function<void(const Node*)>& visit) {
    for (const Node* item : tree.items) {
        if (const auto* block = as<ExternBlock>(item)) {
            std::ranges::for_each(block->members, visit);
        } else {
            visit(item);
        }
    }
}

} // namespace

json::Value Answers::symbols(const std::string& path) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    const auto& tokens = module->tree.source.tokens;
    const std::function<void(const Node*, bool, json::Array&)> add = [&](const Node* node, bool isMember, json::Array& list) {
        const auto* test = as<TestDecl>(node);
        const Name name = nameOf(node);
        const uint32_t token = test != nullptr ? test->name : name.token;
        if ((!name && test == nullptr) || node->endToken <= node->firstToken) {
            return;
        }
        const std::string text = test != nullptr ? "test " + std::string(module->file->text(tokens[token].range)) : std::string(name.text);
        json::Object symbol{{"name", json::fixUTF8(text)}, {"kind", symbolKind(node, isMember)},
                            {"range", rangeOf(*module, {tokens[node->firstToken].range.begin, tokens[node->endToken - 1].range.end})},
                            {"selectionRange", rangeOf(*module, tokens[token].range)}};
        json::Array children;
        for (const Node* member : membersOf(node)) {
            add(member, true, children);
        }
        if (!children.empty()) {
            symbol["children"] = std::move(children);
        }
        list.push_back(std::move(symbol));
    };
    json::Array result;
    forEachItem(module->tree, [&](const Node* item) { add(item, false, result); });
    return result;
}

/// Whether a name has all of these letters in the same order. The editor knows which names fit best.
static bool hasLetters(std::string_view name, std::string_view wanted) {
    size_t found = 0;
    for (const char letter : name) {
        found += found < wanted.size() && llvm::toLower(letter) == llvm::toLower(wanted[found]) ? 1 : 0;
    }
    return found == wanted.size();
}

json::Value Answers::symbolsOfAll(const std::string& query) {
    json::Array result;
    std::set<std::string> seen;
    for (const std::shared_ptr<const View>& view : workspace.allViews()) {
        for (const Module& module : view->analysis.set.modules) {
            if (!Workspace::isOwn(*view, module) || !seen.insert(module.file->path()).second) {
                continue;
            }
            const auto& tokens = module.tree.source.tokens;
            const auto add = [&](const Node* node, bool isMember, const std::string& container) {
                const Name name = nameOf(node);
                if (name && hasLetters(name.text, query) && result.size() < 5000) {
                    result.push_back(json::Object{{"name", std::string(name.text)}, {"kind", symbolKind(node, isMember)}, {"containerName", container},
                                                  {"location", locationOf(module, tokens[name.token].range)}});
                }
            };
            forEachItem(module.tree, [&](const Node* item) {
                add(item, false, module.name);
                for (const Node* member : membersOf(item)) {
                    add(member, true, module.name + "." + std::string(nameOf(item).text));
                }
            });
        }
    }
    return result;
}

json::Value Answers::foldings(const std::string& path) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    json::Array result;
    const auto add = [&](uint32_t first, uint32_t last, const char* kind) {
        if (last > first) {
            json::Object range{{"startLine", first - 1}, {"endLine", last - 1}};
            if (kind != nullptr) {
                range["kind"] = kind;
            }
            result.push_back(std::move(range));
        }
    };
    const auto lineOf = [&](uint32_t offset) { return module->file->lineColumn(offset).line; };
    std::vector<uint32_t> open;
    for (const Token& token : module->tree.source.tokens) {
        if (token.kind == TokenKind::LeftBrace || token.kind == TokenKind::LeftBracket || token.kind == TokenKind::LeftParen) {
            open.push_back(lineOf(token.range.begin));
        } else if ((token.kind == TokenKind::RightBrace || token.kind == TokenKind::RightBracket || token.kind == TokenKind::RightParen) && !open.empty()) {
            add(open.back(), lineOf(token.range.begin) - 1, nullptr);
            open.pop_back();
        }
    }
    const auto& comments = module->tree.source.comments;
    for (size_t i = 0; i < comments.size();) {
        const uint32_t first = lineOf(comments[i].begin);
        uint32_t last = lineOf(comments[i].end);
        while (++i < comments.size() && lineOf(comments[i].begin) == last + 1) {
            last = lineOf(comments[i].end);
        }
        add(first, last, "comment");
    }
    uint32_t firstImport = 0;
    uint32_t lastImport = 0;
    for (const Node* item : module->tree.items) {
        if (item->kind == NodeKind::ImportDecl || item->kind == NodeKind::HeaderImportDecl) {
            lastImport = lineOf(module->tree.source.tokens[item->firstToken].range.begin);
            firstImport = firstImport == 0 ? lastImport : firstImport;
        }
    }
    add(firstImport, lastImport, "imports");
    return result;
}

json::Value Answers::selections(const std::string& path, const std::vector<EditorPosition>& positions) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    const auto& tokens = module->tree.source.tokens;
    json::Array result;
    for (const EditorPosition position : positions) {
        const uint32_t offset = workspace.offsetOf(*module->file, position);
        std::vector<SourceRange> ranges{{0, static_cast<uint32_t>(module->file->text().size())}};
        const auto add = [&](SourceRange range) {
            const SourceRange outer = ranges.back();
            const bool fits = range.begin <= offset && offset <= range.end && range.begin >= outer.begin && range.end <= outer.end;
            if (fits && (range.begin != outer.begin || range.end != outer.end)) {
                ranges.push_back(range);
            }
            return fits;
        };
        const std::function<void(const Node*)> visit = [&](const Node* node) {
            if (node->endToken > node->firstToken && add({tokens[node->firstToken].range.begin, tokens[node->endToken - 1].range.end})) {
                forEachChild(node, visit);
            }
        };
        std::ranges::for_each(module->tree.items, visit);
        for (const Token& token : tokens) {
            if (token.kind == TokenKind::Name) {
                add(token.range);
            }
        }
        json::Value selection = nullptr;
        for (const SourceRange range : ranges) {
            json::Object next{{"range", rangeOf(*module, range)}};
            if (selection.getAsObject() != nullptr) {
                next["parent"] = std::move(selection);
            }
            selection = std::move(next);
        }
        result.push_back(std::move(selection));
    }
    return result;
}

// ------------------------------------------------------------ colors, hints and style

namespace {

enum class Color : uint8_t { Namespace, Type, TypeParameter, Function, Method, Variable, Parameter, Property, EnumMember, Keyword, String, Number, Comment, Decorator };

constexpr std::string_view colorTexts[] = {"namespace", "type", "typeParameter", "function", "method", "variable", "parameter",
                                           "property", "enumMember", "keyword", "string", "number", "comment", "decorator"};

Color colorOf(NameKind kind) {
    switch (kind) {
    case NameKind::Module: return Color::Namespace;
    case NameKind::Type: return Color::Type;
    case NameKind::TypeParameter: return Color::TypeParameter;
    case NameKind::ValueParameter:
    case NameKind::Parameter: return Color::Parameter;
    case NameKind::Function:
    case NameKind::Builtin: return Color::Function;
    case NameKind::Method: return Color::Method;
    case NameKind::Field: return Color::Property;
    case NameKind::Variant: return Color::EnumMember;
    default: return Color::Variable;
    }
}

} // namespace

json::Array Answers::colorNames() {
    json::Array result;
    for (const std::string_view name : colorTexts) {
        result.push_back(std::string(name));
    }
    return result;
}

json::Value Answers::colors(const std::string& path) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    struct Piece {
        SourceRange range;
        Color color;
        bool isReadOnly;
    };
    std::vector<Piece> pieces;
    const std::string_view text = module->file->text();
    for (const Token& token : module->tree.source.tokens) {
        if (token.kind == TokenKind::Name) {
            if (const NameUse* use = view->index.find(module, token.range.begin); use != nullptr && use->range.begin == token.range.begin) {
                const Definition& known = *use->definition;
                const bool isValue = known.kind == NameKind::Local || known.kind == NameKind::Parameter || known.kind == NameKind::Global;
                pieces.push_back({token.range, colorOf(known.kind), isValue && !known.isMutable});
            }
        } else if (token.kind == TokenKind::String || token.kind == TokenKind::RawString || token.kind == TokenKind::Character) {
            pieces.push_back({token.range, Color::String, false});
        } else if (token.kind == TokenKind::Integer || token.kind == TokenKind::Float) {
            pieces.push_back({token.range, Color::Number, false});
        } else if (token.kind == TokenKind::Attribute) {
            pieces.push_back({token.range, Color::Decorator, false});
        } else if (isKeyword(token.kind)) {
            pieces.push_back({token.range, Color::Keyword, false});
        }
    }
    for (const SourceRange comment : module->tree.source.comments) {
        pieces.push_back({comment, Color::Comment, false});
    }
    std::ranges::stable_sort(pieces, {}, [](const Piece& piece) { return piece.range.begin; });
    // Code inside of a text comes after the text, whose rest continues behind it.
    std::vector<Piece> flat;
    std::vector<Piece> texts;
    const auto closeUntil = [&](uint32_t offset) {
        while (!texts.empty() && texts.back().range.end <= offset) {
            flat.push_back(texts.back());
            texts.pop_back();
        }
    };
    for (const Piece& piece : pieces) {
        closeUntil(piece.range.begin);
        if (!texts.empty()) {
            Piece before = texts.back();
            before.range.end = piece.range.begin;
            flat.push_back(before);
            texts.back().range.begin = piece.range.end;
        }
        if (piece.color == Color::String) {
            texts.push_back(piece);
        } else {
            flat.push_back(piece);
        }
    }
    closeUntil(static_cast<uint32_t>(text.size()));
    json::Array data;
    EditorPosition last;
    for (const Piece& piece : flat) {
        // Editors want one piece for each line.
        for (uint32_t begin = piece.range.begin; begin < piece.range.end;) {
            const uint32_t end = static_cast<uint32_t>(std::min<size_t>(text.find('\n', begin), piece.range.end));
            const EditorPosition from = workspace.positionOf(*module->file, begin);
            const EditorPosition to = workspace.positionOf(*module->file, end);
            if (to.column > from.column) {
                for (const uint32_t each : {from.line - last.line, from.line == last.line ? from.column - last.column : from.column, to.column - from.column,
                                            static_cast<uint32_t>(piece.color), piece.isReadOnly ? 1U : 0U}) {
                    data.push_back(each);
                }
                last = from;
            }
            begin = end + 1;
        }
    }
    return json::Object{{"data", std::move(data)}};
}

json::Value Answers::typeHints(const std::string& path, EditorPosition from, EditorPosition to) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    json::Array result;
    const uint32_t begin = workspace.offsetOf(*module->file, from);
    const uint32_t end = workspace.offsetOf(*module->file, to);
    const auto& tokens = module->tree.source.tokens;
    for (size_t i = 1; i < tokens.size(); ++i) {
        const Token& token = tokens[i];
        if (token.kind != TokenKind::Name || token.range.begin < begin || token.range.end > end) {
            continue;
        }
        const TokenKind before = tokens[i - 1].kind;
        const Definition* known = definitionAt(*view, module, token.range.begin);
        const bool isInferred = before == TokenKind::Val || before == TokenKind::Var || before == TokenKind::LeftParen || before == TokenKind::Comma;
        if (!isInferred || known == nullptr || known->kind != NameKind::Local || known->range.begin != token.range.begin || known->type == nullptr ||
            known->type->isError()) {
            continue;
        }
        std::string text = toString(known->type);
        if (text.size() > 40) {
            text = text.substr(0, 37) + "...";
        }
        result.push_back(json::Object{{"position", positionToJson(workspace.positionOf(*module->file, token.range.begin))},
                                      {"label", json::fixUTF8(text)}, {"kind", 1}, {"paddingRight", true}});
    }
    return result;
}

json::Value Answers::formatting(const std::string& path) {
    std::optional<std::string> text = workspace.textOf(path);
    if (!text) {
        return nullptr;
    }
    const SourceFile file(path, std::move(*text));
    Diagnostics diagnostics;
    SyntaxTree tree;
    parse(file, diagnostics, tree);
    if (diagnostics.hasErrors()) {
        return nullptr;
    }
    const std::string better = format(tree);
    const std::string_view old = file.text();
    if (better == old) {
        return json::Array();
    }
    // The cursor stays where it is if only the lines that differ are replaced.
    const auto same = static_cast<size_t>(std::ranges::mismatch(old, better).in1 - old.begin());
    const size_t begin = same == 0 ? 0 : old.rfind('\n', same - 1) + 1;
    size_t tail = 0;
    const size_t most = std::min(old.size(), better.size()) - begin;
    while (tail < most && old[old.size() - 1 - tail] == better[better.size() - 1 - tail]) {
        ++tail;
    }
    while (tail > 0 && old[old.size() - tail - 1] != '\n') {
        --tail; // Up to the start of a line, which also keeps characters whole.
    }
    Module module;
    module.file = std::make_unique<SourceFile>(path, std::string(old));
    return json::Array{json::Object{{"range", rangeOf(module, {static_cast<uint32_t>(begin), static_cast<uint32_t>(old.size() - tail)})},
                                    {"newText", better.substr(begin, better.size() - tail - begin)}}};
}

// ------------------------------------------------------------ problems

std::map<std::string, json::Array> Answers::problems() {
    std::map<std::string, json::Array> result;
    const std::vector<std::shared_ptr<const View>> views = workspace.allViews();
    // A file of one project may be used by another one. Its own project knows best what is wrong with it.
    for (const bool ofOwn : {true, false}) {
        for (const std::shared_ptr<const View>& view : views) {
            addProblems(*view, ofOwn, result);
        }
    }
    return result;
}

void Answers::addProblems(const View& view, bool ofOwn, std::map<std::string, json::Array>& result) {
    // Broken syntax only leads to more errors about the same places.
    const bool hasSyntaxErrors = view.analysis.set.hasSyntaxErrors();
    for (const Module& module : view.analysis.set.modules) {
        const bool isOwn = Workspace::isOwn(view, module);
        if (isOwn != ofOwn || (!isOwn && !workspace.isOpen(module.file->path()))) {
            continue;
        }
        const auto [found, isNew] = result.try_emplace(workspace.pathOf(module));
        if (!isNew) {
            continue;
        }
        json::Array& list = found->second;
        if (hasSyntaxErrors && !module.hasSyntaxErrors) {
            continue;
        }
        for (const Diagnostic& each : module.diagnostics.all()) {
            json::Object item{{"range", rangeOf(module, each.range)}, {"severity", each.severity == Severity::Error ? 1 : 2}, {"source", "crucio"},
                              {"message", json::fixUTF8(each.message + (each.hint.empty() ? "" : "\nhelp: " + each.hint))}};
            if (each.severity == Severity::Warning && each.message.starts_with("the import '")) {
                item["tags"] = json::Array{1};
            }
            list.push_back(std::move(item));
            if (hasSyntaxErrors && list.size() >= 20) {
                break;
            }
        }
    }
}

/// Finds the braces after a place, and what to write in front of the last one.
static void addMissing(const Module& module, uint32_t place, const std::vector<std::string>& lines, const std::function<void(uint32_t, const std::string&)>& add) {
    const std::vector<Token>& tokens = module.tree.source.tokens;
    const std::string_view text = module.file->text();
    size_t i = static_cast<size_t>(std::ranges::lower_bound(tokens, place, {}, [](const Token& token) { return token.range.begin; }) - tokens.begin());
    int round = 0;
    for (; i < tokens.size() && (tokens[i].kind != TokenKind::LeftBrace || round > 0); ++i) {
        round += tokens[i].kind == TokenKind::LeftParen ? 1 : tokens[i].kind == TokenKind::RightParen ? -1 : 0;
    }
    const size_t first = i;
    for (int depth = 0; i < tokens.size(); ++i) {
        depth += tokens[i].kind == TokenKind::LeftBrace ? 1 : tokens[i].kind == TokenKind::RightBrace ? -1 : 0;
        if (depth == 0) {
            break;
        }
    }
    if (i >= tokens.size()) {
        return;
    }
    const uint32_t end = tokens[i].range.begin;
    const uint32_t before = tokens[i - 1].range.end;
    const bool isEmpty = i == first + 1;
    const bool needsComma = !isEmpty && tokens[i - 1].kind != TokenKind::Comma && lines.front().ends_with(',');
    const size_t lineStart = text.rfind('\n', end) + 1;
    const std::string_view indentation = text.substr(lineStart, end - lineStart);
    if (indentation.find_first_not_of(" \t") != std::string_view::npos) { // All in one line.
        std::string written = needsComma ? "," : "";
        for (const std::string& line : lines) {
            written += " " + line;
        }
        if (written.ends_with(',')) {
            written.pop_back();
        }
        add(before, written + (before == end ? " " : ""));
        return;
    }
    std::string written = needsComma ? "," : "";
    for (const std::string& line : lines) {
        written += std::format("\n{}    {}", indentation, line);
    }
    add(needsComma ? before : static_cast<uint32_t>(text.find('\n', before)), written); // Behind a comment in the last line.
}

json::Value Answers::fixes(const std::string& path, EditorPosition from, EditorPosition to) {
    const std::shared_ptr<const View> view = workspace.viewOf(path);
    const Module* module = view != nullptr ? workspace.moduleAt(*view, path) : nullptr;
    if (module == nullptr) {
        return nullptr;
    }
    const uint32_t begin = workspace.offsetOf(*module->file, from);
    const uint32_t end = workspace.offsetOf(*module->file, to);
    json::Array result;
    const auto add = [&](const std::string& title, SourceRange range, const std::string& text) {
        json::Array edits{json::Object{{"range", rangeOf(*module, range)}, {"newText", text}}};
        result.push_back(json::Object{{"title", title}, {"kind", "quickfix"},
                                      {"edit", json::Object{{"changes", json::Object{{addressOf(path), std::move(edits)}}}}}});
    };
    const auto quotedIn = [](std::string_view text, std::string_view before) -> std::string_view {
        const size_t start = text.find(before);
        if (start == std::string_view::npos) {
            return {};
        }
        text.remove_prefix(start + before.size());
        return text.substr(0, text.find('\''));
    };
    for (const Diagnostic& each : module->diagnostics.all()) {
        if (each.range.end < begin || each.range.begin > end) {
            continue;
        }
        const SourceRange start{each.range.begin, each.range.begin};
        for (const std::string_view word : {"try", "unsafe"}) {
            if (each.hint.starts_with(std::format("write '{}' before", word)) || each.hint.contains(std::format("; write '{}' before", word))) {
                add(std::format("Write '{}'", word), start, std::string(word) + " ");
            }
        }
        for (const std::string_view text : {"there is no module '", "there is no '"}) {
            const std::string_view missing = quotedIn(each.message, text);
            for (const std::string& name : missing.empty() ? std::vector<std::string>() : workspace.importableModules(path)) {
                if (name == missing || name.ends_with("." + std::string(missing))) {
                    const uint32_t place = placeForImport(*module);
                    add(std::format("Import '{}'", name), {place, place}, textForImport(*module, name));
                }
            }
        }
        if (each.message.starts_with("the import '") && each.severity == Severity::Warning) {
            for (const Node* item : module->tree.items) {
                const SourceRange whole{module->tree.source.tokens[item->firstToken].range.begin, module->tree.source.tokens[item->endToken - 1].range.end};
                const bool isImport = item->kind == NodeKind::ImportDecl || item->kind == NodeKind::HeaderImportDecl;
                if (isImport && whole.begin <= each.range.begin && each.range.end <= whole.end) {
                    const std::string_view text = module->file->text();
                    add("Remove the import", {whole.begin, whole.end + (whole.end < text.size() && text[whole.end] == '\n' ? 1 : 0)}, "");
                }
            }
        }
        if (const auto missing = view->index.missing.find({module, each.range.begin}); missing != view->index.missing.end()) {
            const bool areCases = each.message.starts_with("this 'switch' has no case for ");
            if (areCases || each.message.starts_with("the field '")) {
                addMissing(*module, each.range.begin, missing->second, [&](uint32_t where, const std::string& text) {
                    add(areCases ? "Add the missing cases" : missing->second.size() == 1 ? "Add the missing field" : "Add the missing fields", {where, where}, text);
                });
            }
        }
        if (const std::string_view better = quotedIn(each.hint, "call it '"); !better.empty()) {
            std::string problem;
            json::Value edit = rename(path, workspace.positionOf(*module->file, each.range.begin), std::string(better), problem);
            if (edit.getAsObject() != nullptr) {
                result.push_back(json::Object{{"title", std::format("Rename to '{}'", better)}, {"kind", "quickfix"}, {"edit", std::move(edit)}});
            }
        }
    }
    return result;
}

} // namespace crucio
