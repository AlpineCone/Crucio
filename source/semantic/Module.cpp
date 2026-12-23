#include "semantic/Module.h"

#include "Library.h"
#include "syntax/Comments.h"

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
    Loader(const FileReader& read, ModuleSet& set) : read(read), set(set) {}

    Module* load(const std::string& name, const std::string& path, const Package* package) {
        std::string text;
        return read(path, text) ? &add(name, path, std::move(text), package) : nullptr;
    }

    Module& add(const std::string& name, const std::string& path, std::string text, const Package* package) {
        Module& module = set.modules.emplace_back();
        module.name = name;
        module.package = package;
        module.file = std::make_unique<SourceFile>(path, std::move(text));
        parse(*module.file, module.diagnostics, module.tree, ParseMode::File);
        module.hasSyntaxErrors = module.diagnostics.hasErrors();
        known[name] = &module;
        return module;
    }

    /// Gives a project file the types that can stand in it.
    void loadProjects(Module& module) { module.projects = library("std.projects"); }

    /// Goes on until the imports of every module are loaded.
    void loadImports(SampleSource samples, const Package* project) {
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
            const bool hasSamples = samples == SampleSource::Library   ? module.isLibrary && module.name.starts_with("std.")
                                    : samples == SampleSource::Project ? !module.isLibrary && module.package == project
                                                                       : false;
            if (hasSamples && !module.isSample && !module.hasSyntaxErrors) {
                for (Sample& sample : findSamples(module.tree, module.name)) {
                    const std::string name = std::format("{}.sample{}", module.name, sample.line);
                    add(name, module.file->path(), std::move(sample.text), module.package).isSample = true;
                }
            }
        }
    }

private:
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
                Module& module = add(name, path, each->text, nullptr);
                module.isLibrary = true;
                return &module;
            }
        }
        return nullptr;
    }

    Module* follow(Module& from, const ImportDecl& import) {
        if (std::ranges::any_of(import.path, [](const Name& part) { return !part; })) {
            return nullptr; // A syntax error.
        }
        const Package* package = from.package;
        size_t first = 0;
        if (package != nullptr) {
            if (const auto used = package->dependencies.find(import.path[0].text); used != package->dependencies.end()) {
                package = used->second;
                first = 1;
            }
        }
        std::string name = package != nullptr ? package->name : "";
        std::filesystem::path path = package != nullptr ? package->folder : std::filesystem::path();
        const auto add = [&](std::string_view part) {
            name += (name.empty() ? "" : ".") + std::string(part);
            path /= part;
        };
        for (size_t i = first; i < import.path.size(); ++i) {
            add(import.path[i].text);
        }
        if (first == import.path.size()) {
            add(package->mainModule);
        }
        const auto& tokens = from.tree.source.tokens;
        const SourceRange range{tokens[import.path.front().token].range.begin,
                                tokens[import.path.back().token].range.end};
        if (import.path[0].text == "std") {
            name = name.substr(package == nullptr || package->name.empty() ? 0 : package->name.size() + 1);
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
        if (const auto found = known.find(name); found != known.end()) {
            return found->second;
        }
        path += ".cru";
        Module* module = load(name, path.generic_string(), package);
        if (module == nullptr) {
            from.diagnostics.error(range, std::format("there is no module '{}'", name),
                                   std::format("it would be the file '{}'", path.generic_string()));
        }
        return module;
    }
};

} // namespace

bool loadModules(const std::string& path, const FileReader& read, ModuleSet& set, const Package* package, SampleSource samples) {
    const std::filesystem::path file(path);
    if (package == nullptr) {
        package = &set.own;
        set.own.folder = file.parent_path();
    }
    std::string name;
    std::filesystem::path inside = file.lexically_relative(package->folder);
    if (inside.empty() || *inside.begin() == "..") {
        inside = file.filename();
    }
    for (const std::filesystem::path& part : inside.replace_extension()) {
        name += (name.empty() ? "" : ".") + part.string();
    }
    Loader loader(read, set);
    Module* const main = loader.load(name, path, package);
    if (main == nullptr) {
        return false;
    }
    if (file.filename() == "project.cru") {
        loader.loadProjects(*main);
    }
    loader.loadImports(samples, package);
    return true;
}

std::string importWholeLibrary() {
    std::string text;
    for (const LibraryModule* each = libraryModules; each->name != nullptr; ++each) {
        if (std::string_view(each->name).starts_with("std.")) {
            text += std::format("import {};\n", each->name);
        }
    }
    return text;
}

} // namespace crucio
