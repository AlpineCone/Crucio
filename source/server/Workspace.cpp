#include "server/Workspace.h"

#include "Library.h"
#include "driver/Files.h"

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/xxhash.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <set>

namespace crucio {

namespace fs = std::filesystem;

namespace {

/// The bytes of a character in UTF-8 that begins with this one.
uint32_t lengthOf(char first) {
    const auto byte = static_cast<unsigned char>(first);
    return byte < 0x80 ? 1 : byte < 0xE0 ? 2 : byte < 0xF0 ? 3 : 4;
}

bool isInside(const fs::path& path, const fs::path& folder) {
    const fs::path inside = path.lexically_relative(folder);
    return !inside.empty() && *inside.begin() != "..";
}

/// The name for an import of a file, or nothing if none is possible.
std::string moduleName(const fs::path& path, const fs::path& folder) {
    std::string name;
    fs::path inside = path.lexically_relative(folder);
    for (const fs::path& part : inside.replace_extension()) {
        const std::string text = part.string();
        const bool isName = !text.empty() && keywordKind(text) == TokenKind::Name && !llvm::isDigit(text[0]) &&
                            std::ranges::all_of(text, [](char c) { return llvm::isAlnum(c) || c == '_'; });
        if (!isName) {
            return {};
        }
        name += (name.empty() ? "" : ".") + text;
    }
    return name;
}

} // namespace

const Module* View::find(const std::string& path) const {
    if (analysis.set.core.file != nullptr && analysis.set.core.file->path() == path) {
        return &analysis.set.core;
    }
    for (const Module& module : analysis.set.modules) {
        if (module.file != nullptr && module.file->path() == path) {
            return &module;
        }
    }
    return nullptr;
}

void Workspace::open(const std::string& path, std::string text) {
    documents[path] = std::move(text);
    forgetFile(path);
}

void Workspace::close(const std::string& path) {
    documents.erase(path);
    forgetFile(path);
}

/// Other projects stay as they are, so they need not be checked again.
void Workspace::forgetFile(const std::string& path) {
    std::erase_if(views, [&](const auto& each) {
        const View& view = *each.second;
        return view.project == nullptr || view.find(path) != nullptr ||
               std::ranges::any_of(view.project->packages, [&](const Package& package) { return isInside(path, package.folder); });
    });
}

std::vector<std::string> Workspace::openPaths() const {
    std::vector<std::string> result;
    for (const auto& [path, text] : documents) {
        result.push_back(path);
    }
    return result;
}

std::optional<std::string> Workspace::textOf(const std::string& path) const {
    if (const auto found = documents.find(path); found != documents.end()) {
        return found->second;
    }
    std::string text;
    return readSource(path, text) ? std::optional(std::move(text)) : std::nullopt;
}

std::shared_ptr<const ProjectGraph> Workspace::projectOf(const std::string& path) {
    const std::optional<fs::path> folder = findProject(fs::path(path).parent_path());
    if (!folder) {
        return nullptr;
    }
    std::error_code failure;
    const fs::file_time_type changed = fs::last_write_time(*folder / "project.cru", failure);
    const auto [known, isNew] = projects.try_emplace(folder->generic_string());
    if (isNew || known->second.changed != changed) {
        known->second.changed = changed;
        auto graph = std::make_shared<ProjectGraph>();
        if (loadProject(*folder, TargetOptions(), *graph)) {
            known->second.graph = std::move(graph);
        }
    }
    return known->second.graph;
}

std::vector<std::string> Workspace::modulesOf(const ProjectGraph& graph) const {
    const fs::path& folder = graph.packages.front().folder;
    std::set<std::string> names;
    std::error_code failure;
    for (fs::recursive_directory_iterator at(folder, fs::directory_options::skip_permission_denied, failure), end; !failure && at != end; at.increment(failure)) {
        const std::string file = at->path().filename().string();
        if (file.starts_with(".") || file == "build") {
            at.disable_recursion_pending();
        } else if (at->path().extension() == ".cru") {
            names.insert(moduleName(at->path(), folder));
        }
    }
    for (const auto& [path, text] : documents) {
        if (isInside(path, folder) && fs::path(path).extension() == ".cru") {
            names.insert(moduleName(path, folder));
        }
    }
    names.erase("");
    names.erase("project");
    return {names.begin(), names.end()};
}

const std::string& Workspace::folderOfLibrary() {
    if (!libraryFolder.empty()) {
        return libraryFolder;
    }
    std::string all = coreSource;
    for (const LibraryModule* each = libraryModules; each->name != nullptr; ++each) {
        all += each->text;
    }
    llvm::SmallString<128> folder;
    if (!llvm::sys::path::cache_directory(folder)) {
        llvm::sys::path::system_temp_directory(false, folder);
    }
    llvm::sys::path::append(folder, "crucio", "library-" + llvm::utohexstr(llvm::xxh3_64bits(all), true, 16));
    libraryFolder = fs::path(folder.str().str()).generic_string();
    const auto write = [&](std::string name, const char* text) {
        std::ranges::replace(name, '.', '/');
        const fs::path file = fs::path(libraryFolder) / (name + ".cru");
        std::error_code failure;
        if (!fs::exists(file, failure)) {
            fs::create_directories(file.parent_path(), failure);
            std::ofstream(file, std::ios::binary) << text;
        }
    };
    write("core", coreSource);
    for (const LibraryModule* each = libraryModules; each->name != nullptr; ++each) {
        write(each->name, each->text);
    }
    return libraryFolder;
}

const Module* Workspace::moduleAt(const View& view, const std::string& path) {
    const std::string& folder = folderOfLibrary();
    return view.find(path.starts_with(folder + "/") ? path.substr(folder.size() + 1) : path);
}

std::string Workspace::pathOf(const Module& module) {
    const std::string& path = module.file->path();
    return module.isLibrary && fs::path(path).is_relative() ? folderOfLibrary() + "/" + path : path;
}

bool Workspace::isOwn(const View& view, const Module& module) {
    return !module.isLibrary && !module.isHeader && module.file != nullptr && !module.isSample && module.file->path() != view.made &&
           (view.project == nullptr || module.package == &view.project->packages.front());
}

std::vector<std::shared_ptr<const ProjectGraph>> Workspace::openProjects() {
    std::vector<std::shared_ptr<const ProjectGraph>> result;
    for (const std::string& folder : folders) {
        std::shared_ptr<const ProjectGraph> graph = projectOf(folder + "/project.cru");
        // The folder may also be a small part of a project, which is not open then.
        if (graph != nullptr && isInside(graph->packages.front().folder.generic_string(), folder)) {
            result.push_back(std::move(graph));
        }
    }
    return result;
}

bool Workspace::canChange(const View& view, const Module& module) {
    if (isOwn(view, module)) {
        return true;
    }
    return view.project != nullptr && module.package != nullptr && !module.isLibrary && !module.isHeader && module.file != nullptr && !module.isSample &&
           std::ranges::any_of(openProjects(), [&](const auto& graph) { return graph->packages.front().folder == module.package->folder; });
}

Workspace::Entry Workspace::entryOf(const std::string& path, bool isAlone) {
    if (isInside(path, folderOfLibrary())) {
        return {.source = "library.cru", .text = importWholeLibrary(), .project = nullptr};
    }
    if (fs::path(path).filename() == "project.cru") {
        return {.source = path, .text = {}, .project = nullptr};
    }
    std::shared_ptr<const ProjectGraph> graph = projectOf(path);
    if (graph == nullptr || !isInside(path, graph->packages.front().folder) || moduleName(path, graph->packages.front().folder).empty()) {
        return {.source = path, .text = {}, .project = nullptr};
    }
    if (isAlone) {
        return {.source = path, .text = {}, .project = std::move(graph)};
    }
    return entryOfProject(std::move(graph));
}

Workspace::Entry Workspace::entryOfProject(std::shared_ptr<const ProjectGraph> graph) const {
    // Checking everything at once finds each use of a name, wherever it is.
    std::string text;
    size_t count = 0;
    for (const std::string& name : modulesOf(*graph)) {
        text += std::format("import {} as module{};\n", name, ++count);
    }
    return {.source = (graph->packages.front().folder / "all modules.cru").generic_string(), .text = std::move(text), .project = std::move(graph)};
}

std::shared_ptr<View> Workspace::check(const Entry& entry, const std::map<std::string, std::string>& texts, const std::string& path,
                                       std::optional<uint32_t> offset) {
    auto view = std::make_shared<View>();
    view->project = entry.project;
    if (!usual) {
        usual.emplace();
        usual->isForEditor = true;
        chooseLibrary(*usual);
    }
    Options options = *usual;
    options.source = entry.source;
    if (entry.project != nullptr) {
        options.package = &entry.project->packages.front();
        options.includePaths = entry.project->includeFolders;
        options.defines = entry.project->definitions;
        if (entry.project->loadsLibraries) {
            options.loadsLibraries = true;
            options.libraries = entry.project->libraries;
            chooseLibrary(options);
        }
    }
    if (!entry.text.empty()) {
        view->made = entry.source;
    }
    const FileReader read = [&](const std::string& wanted, std::string& text) {
        if (wanted == view->made) {
            text = entry.text;
            return true;
        }
        if (const auto changed = texts.find(wanted); changed != texts.end()) {
            text = changed->second;
            return true;
        }
        std::optional<std::string> found = textOf(wanted);
        text = found.value_or("");
        return found.has_value();
    };
    Analysis& analysis = view->analysis;
    if (!readProgram(options, read, analysis)) {
        return nullptr;
    }
    analysis.set.modules.front().isSample |= !view->made.empty();
    if (offset) {
        view->index.suggestions.module = view->find(path);
        view->index.suggestions.offset = *offset;
    }
    analysis.headers->read(analysis.set);
    crucio::check(analysis.set, *analysis.headers, analysis.program, &view->index);
    return view;
}

std::shared_ptr<const View> Workspace::viewOf(const std::string& path) {
    return viewOf(entryOf(path, false), path);
}

std::vector<std::shared_ptr<const View>> Workspace::allViews() {
    std::vector<std::shared_ptr<const View>> result;
    const auto add = [&](std::shared_ptr<const View> view) {
        if (view != nullptr && !std::ranges::contains(result, view)) {
            result.push_back(std::move(view));
        }
    };
    for (const std::string& path : openPaths()) {
        add(viewOf(path));
    }
    for (std::shared_ptr<const ProjectGraph>& graph : openProjects()) {
        add(viewOf(entryOfProject(std::move(graph)), ""));
    }
    return result;
}

std::shared_ptr<const View> Workspace::viewOf(const Entry& entry, const std::string& path) {
    if (const auto found = views.find(entry.source); found != views.end()) {
        return found->second;
    }
    if (entry.project == nullptr) {
        // A file that another one imports is best looked at together with that one.
        for (const auto& [source, view] : views) {
            if (view->project == nullptr && view->find(path) != nullptr) {
                return view;
            }
        }
    }
    std::shared_ptr<const View> view = check(entry, {}, path, std::nullopt);
    if (view != nullptr) {
        views[entry.source] = view;
    }
    return view;
}

std::shared_ptr<const View> Workspace::tryText(const std::string& path, const std::string& text, std::optional<uint32_t> offset) {
    Entry entry = entryOf(path, true);
    if (entry.project == nullptr && entry.text.empty()) {
        // Imports start at the folder of the first file, which may be another one.
        for (const auto& [source, view] : views) {
            if (view->project == nullptr && view->made.empty() && view->find(path) != nullptr) {
                entry.source = source;
                break;
            }
        }
    }
    return check(entry, {{path, text}}, path, offset);
}

std::shared_ptr<const View> Workspace::tryTexts(const View& view, const std::map<std::string, std::string>& texts) {
    const std::string& first = view.analysis.set.modules.front().file->path();
    return check(view.project != nullptr ? entryOfProject(view.project) : entryOf(first, false), texts, first, std::nullopt);
}

std::vector<std::string> Workspace::importableModules(const std::string& path) {
    std::vector<std::string> result;
    for (const LibraryModule* each = libraryModules; each->name != nullptr; ++each) {
        if (std::string_view(each->name).starts_with("std.")) {
            result.emplace_back(each->name);
        }
    }
    const std::shared_ptr<const ProjectGraph> graph = projectOf(path);
    if (graph != nullptr && isInside(path, graph->packages.front().folder)) {
        const std::string own = moduleName(path, graph->packages.front().folder);
        std::ranges::copy_if(modulesOf(*graph), std::back_inserter(result), [&](const std::string& name) { return name != own; });
        for (const auto& [name, package] : graph->packages.front().dependencies) {
            result.push_back(name);
        }
        return result;
    }
    std::error_code failure;
    const fs::path folder = fs::path(path).parent_path();
    for (const fs::directory_entry& each : fs::directory_iterator(folder, failure)) {
        if (each.path().extension() == ".cru" && each.path() != fs::path(path) && each.path().filename() != "project.cru") {
            if (std::string name = moduleName(each.path(), folder); !name.empty()) {
                result.push_back(std::move(name));
            }
        }
    }
    return result;
}

uint32_t Workspace::offsetOf(const SourceFile& file, EditorPosition position) const {
    const std::string_view text = file.text();
    if (position.line > file.lineColumn(static_cast<uint32_t>(text.size())).line - 1) {
        return static_cast<uint32_t>(text.size());
    }
    const std::string_view line = file.lineText(position.line + 1);
    uint32_t bytes = 0;
    for (uint32_t units = 0; bytes < line.size() && units < position.column;) {
        const uint32_t length = countsInBytes ? 1 : lengthOf(line[bytes]);
        units += length == 4 ? 2 : 1;
        bytes += length;
    }
    return static_cast<uint32_t>(line.data() - text.data()) + std::min(bytes, static_cast<uint32_t>(line.size()));
}

EditorPosition Workspace::positionOf(const SourceFile& file, uint32_t offset) const {
    const LineColumn place = file.lineColumn(offset);
    EditorPosition result{place.line - 1, 0};
    const std::string_view before = file.lineText(place.line).substr(0, place.column - 1);
    for (uint32_t bytes = 0; bytes < before.size();) {
        const uint32_t length = countsInBytes ? 1 : lengthOf(before[bytes]);
        result.column += length == 4 ? 2 : 1;
        bytes += length;
    }
    return result;
}

} // namespace crucio
