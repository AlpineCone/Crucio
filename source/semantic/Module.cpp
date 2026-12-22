#include "semantic/Module.h"

#include <algorithm>
#include <filesystem>
#include <format>

namespace crucio {

bool ModuleSet::hasErrors() const {
    return std::ranges::any_of(modules, [](const Module& module) { return module.diagnostics.hasErrors(); });
}

bool ModuleSet::hasSyntaxErrors() const {
    return std::ranges::any_of(modules, &Module::hasSyntaxErrors);
}

std::string ModuleSet::render() const {
    std::string out;
    for (const Module& module : modules) {
        out += module.diagnostics.render(*module.file);
    }
    return out;
}

namespace {

class Loader {
public:
    Loader(std::filesystem::path root, const FileReader& read, ModuleSet& set)
        : root(std::move(root)), read(read), set(set) {}

    Module* load(const std::string& name, const std::string& path) {
        std::string text;
        if (!read(path, text)) {
            return nullptr;
        }
        Module& module = set.modules.emplace_back();
        module.name = name;
        module.file = std::make_unique<SourceFile>(path, std::move(text));
        parse(*module.file, module.diagnostics, module.tree, ParseMode::File);
        module.hasSyntaxErrors = module.diagnostics.hasErrors();
        known[name] = &module;
        return &module;
    }

    /// Goes on until the imports of every module are loaded.
    void loadImports() {
        for (size_t i = 0; i < set.modules.size(); ++i) {
            Module& module = set.modules[i];
            for (const Node* item : module.tree.items) {
                if (const auto* import = as<ImportDecl>(item)) {
                    module.imports[import] = follow(module, *import);
                }
            }
        }
    }

private:
    std::filesystem::path root;
    const FileReader& read;
    ModuleSet& set;
    std::map<std::string, Module*> known;

    Module* follow(Module& from, const ImportDecl& import) {
        std::string name;
        std::filesystem::path path = root;
        for (const Name& part : import.path) {
            if (!part) {
                return nullptr; // A syntax error.
            }
            name += (name.empty() ? "" : ".") + std::string(part.text);
            path /= part.text;
        }
        const auto& tokens = from.tree.source.tokens;
        const SourceRange range{tokens[import.path.front().token].range.begin,
                                tokens[import.path.back().token].range.end};
        if (import.path[0].text == "std") {
            from.diagnostics.error(range, "the standard library is not there yet", "it is being built");
            return nullptr;
        }
        if (const auto found = known.find(name); found != known.end()) {
            return found->second;
        }
        path += ".cru";
        Module* module = load(name, path.generic_string());
        if (module == nullptr) {
            from.diagnostics.error(range, std::format("there is no module '{}'", name),
                                   std::format("it would be the file '{}'", path.generic_string()));
        }
        return module;
    }
};

} // namespace

bool loadModules(const std::string& path, const FileReader& read, ModuleSet& set) {
    const std::filesystem::path file(path);
    Loader loader(file.parent_path(), read, set);
    if (loader.load(file.stem().string(), path) == nullptr) {
        return false;
    }
    loader.loadImports();
    return true;
}

} // namespace crucio
