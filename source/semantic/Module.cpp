#include "semantic/Module.h"

#include "Library.h"

#include <algorithm>
#include <filesystem>
#include <format>

namespace crucio {

bool ModuleSet::hasErrors() const {
    return core.diagnostics.hasErrors() ||
           std::ranges::any_of(modules, [](const Module& module) { return module.diagnostics.hasErrors(); });
}

bool ModuleSet::hasSyntaxErrors() const {
    return std::ranges::any_of(modules, &Module::hasSyntaxErrors);
}

std::string ModuleSet::render() const {
    std::string out;
    if (core.file != nullptr) {
        out += core.diagnostics.render(*core.file);
    }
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
        return read(path, text) ? &add(name, path, std::move(text)) : nullptr;
    }

    Module& add(const std::string& name, const std::string& path, std::string text) {
        Module& module = set.modules.emplace_back();
        module.name = name;
        module.file = std::make_unique<SourceFile>(path, std::move(text));
        parse(*module.file, module.diagnostics, module.tree, ParseMode::File);
        module.hasSyntaxErrors = module.diagnostics.hasErrors();
        known[name] = &module;
        return module;
    }

    /// Goes on until the imports of every module are loaded.
    void loadImports() {
        for (size_t i = 0; i < set.modules.size(); ++i) {
            Module& module = set.modules[i];
            for (const Node* item : module.tree.items) {
                if (const auto* import = as<ImportDecl>(item)) {
                    module.imports[import] = follow(module, *import);
                } else if (const auto* header = as<HeaderImportDecl>(item)) {
                    module.imports[header] = findHeader(module, *header);
                } else if (as<TestDecl>(item) != nullptr) {
                    module.testing = library("std.testing");
                }
            }
        }
    }

private:
    std::filesystem::path root;
    const FileReader& read;
    ModuleSet& set;
    std::map<std::string, Module*> known;

    /// Which header an import means. Clang looks for it later.
    Module* findHeader(const Module& from, const HeaderImportDecl& import) {
        std::string_view text = from.file->text(from.tree.source.tokens[import.header].range);
        text = text.substr(1, text.size() - 2);
        // Next to the file that imports it, or else where the system has headers.
        const std::filesystem::path local = std::filesystem::path(from.file->path()).parent_path() / text;
        std::error_code failure;
        const bool isLocal = std::filesystem::is_regular_file(local, failure);
        const std::string path = isLocal ? std::filesystem::absolute(local, failure).lexically_normal().generic_string() : "";
        for (Module& header : set.headers) {
            if (header.headerPath == path && (isLocal || header.name == text)) {
                return &header;
            }
        }
        Module& header = set.headers.emplace_back();
        header.name = text;
        header.headerPath = path;
        header.isHeader = true;
        return &header;
    }

    /// A module that the compiler brings along, or null.
    Module* library(const std::string& name) {
        if (const auto found = known.find(name); found != known.end()) {
            return found->second;
        }
        for (const LibraryModule* each = libraryModules; each->name != nullptr; ++each) {
            if (each->name == name) {
                std::string path = name + ".cru";
                std::ranges::replace(path.begin(), path.end() - 4, '.', '/');
                Module& module = add(name, path, each->text);
                module.isLibrary = true;
                return &module;
            }
        }
        return nullptr;
    }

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
        if (const auto found = known.find(name); found != known.end()) {
            return found->second;
        }
        if (import.path[0].text == "std") {
            if (Module* const found = library(name)) {
                return found;
            }
            std::string all;
            for (const LibraryModule* each = libraryModules; each->name != nullptr; ++each) {
                all += std::format("{}'{}'", all.empty() ? "" : ", ", each->name);
            }
            from.diagnostics.error(range, std::format("the standard library has no '{}'", name), "it has " + all);
            return nullptr;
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
