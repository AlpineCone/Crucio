#include "semantic/NameStyle.h"

#include "syntax/Walk.h"

#include <algorithm>
#include <format>
#include <string>

namespace crucio {

namespace {

bool isUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool isLower(char c) { return c >= 'a' && c <= 'z'; }
char toUpper(char c) { return isLower(c) ? static_cast<char>(c - 'a' + 'A') : c; }
char toLower(char c) { return isUpper(c) ? static_cast<char>(c - 'A' + 'a') : c; }

/// The same words in the right style: `maxUsers` for `MAX_USERS`.
std::string restyle(std::string_view name, bool isType) {
    // Without a small letter, the large ones say nothing about where words start.
    const bool isLoud = std::ranges::none_of(name, isLower);
    std::string result;
    bool startsWord = isType;
    for (const char c : name) {
        if (c == '_') {
            startsWord = !result.empty() || isType;
            continue;
        }
        if (startsWord) {
            result += toUpper(c);
        } else {
            result += isLoud || result.empty() ? toLower(c) : c;
        }
        startsWord = false;
    }
    // `HTTPServer` is `httpServer` and not `hTTPServer`.
    for (size_t i = 1; !isType && !isLoud && isUpper(name[0]) && i + 1 < result.size(); ++i) {
        if (!isUpper(result[i]) || isLower(result[i + 1])) {
            break;
        }
        result[i] = toLower(result[i]);
    }
    return result;
}

bool isInStyle(std::string_view name, bool isType) {
    return !name.empty() && !(isType ? isLower(name[0]) : isUpper(name[0])) && !name.contains('_');
}

class StyleCheck {
public:
    explicit StyleCheck(Module& module) : module(module) {}

    void visit(const Node* node) {
        if (const auto* function = as<FunctionDecl>(node)) {
            // C decides what its things are called.
            if (function->externToken == 0 && !isInC) {
                other(function->name, "function");
            }
            if (function->body != nullptr || (function->externToken == 0 && !isInC)) {
                parameters(function->parameters);
            }
            generics(function->generics);
        } else if (const auto* inlined = as<InlineFunction>(node)) {
            parameters(inlined->parameters);
        } else if (const auto* structure = as<StructDecl>(node)) {
            type(structure->name, structure->isUnion ? "union" : "struct");
            generics(structure->generics);
        } else if (const auto* enumeration = as<EnumDecl>(node)) {
            type(enumeration->name, "enum");
            generics(enumeration->generics);
        } else if (const auto* contract = as<InterfaceDecl>(node)) {
            type(contract->name, "interface");
            generics(contract->generics);
        } else if (const auto* alias = as<AliasDecl>(node)) {
            type(alias->name, "type");
            generics(alias->generics);
        } else if (const auto* variant = as<VariantDecl>(node)) {
            type(variant->name, "value of an enum");
            parameters(variant->payload);
        } else if (const auto* global = as<GlobalDecl>(node)) {
            if (!isInC) {
                other(global->name, "variable");
            }
        } else if (const auto* field = as<FieldDecl>(node)) {
            other(field->name, "field");
        } else if (const auto* local = as<LocalStmt>(node)) {
            if (!(buildsType && local->type == nullptr && isInStyle(local->name.text, true))) {
                other(local->name, "variable");
            }
        } else if (const auto* loop = as<ForStmt>(node)) {
            other(loop->label, "label");
            other(loop->index, "variable");
            other(loop->item.name, "variable");
        } else if (const auto* repeated = as<WhileStmt>(node)) {
            other(repeated->label, "label");
        } else if (const auto* caught = as<CatchExpr>(node)) {
            other(caught->error, "variable");
        } else if (const auto* choice = as<SwitchExpr>(node)) {
            for (const SwitchArm& arm : choice->arms) {
                for (const Pattern& pattern : arm.patterns) {
                    for (const Binding& binding : pattern.bindings) {
                        other(binding.name, "variable");
                    }
                }
            }
        }
        const bool wasInC = isInC;
        const bool builtType = buildsType;
        if (const auto* function = as<FunctionDecl>(node)) {
            const auto* result = as<NamedType>(function->result);
            buildsType = result != nullptr && result->path.size() == 1 && result->path[0].text == "Type";
        }
        isInC = as<ExternBlock>(node) != nullptr;
        forEachChild(node, [this](const Node* child) { visit(child); });
        isInC = wasInC;
        buildsType = builtType;
    }

private:
    Module& module;
    bool isInC = false; ///< Right inside an `extern "C"` block.
    bool buildsType = false; ///< In a function whose variables can be types.

    void parameters(List<Parameter> list) {
        for (const Parameter& parameter : list) {
            if (parameter.kind == Parameter::Kind::Normal) {
                other(parameter.name, "parameter");
            }
        }
    }
    void generics(List<GenericParameter> list) {
        for (const GenericParameter& parameter : list) {
            parameter.type == nullptr ? type(parameter.name, "type") : other(parameter.name, "parameter");
        }
    }
    void type(const Name& name, std::string_view what) { check(name, what, true); }
    void other(const Name& name, std::string_view what) { check(name, what, false); }

    void check(const Name& name, std::string_view what, bool isType) {
        if (!name || name.text == "_") {
            return;
        }
        if (isInStyle(name.text, isType)) {
            return;
        }
        const std::string better = restyle(name.text, isType);
        const bool isPossible = !better.empty() && better != name.text && !(better[0] >= '0' && better[0] <= '9') &&
                                keywordKind(better) == TokenKind::Name;
        module.diagnostics.warning(module.tree.source.tokens[name.token].range,
                                   std::format("the name of {} {} is written in {}", what == "enum" || what == "interface" ? "an" : "a",
                                               what, isType ? "PascalCase" : "camelCase"),
                                   isPossible ? std::format("call it '{}'", better) : "");
    }
};

} // namespace

void checkNameStyle(Module& module) {
    for (const Node* item : module.tree.items) {
        StyleCheck(module).visit(item);
    }
}

} // namespace crucio
