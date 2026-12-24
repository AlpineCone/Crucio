#pragma once

#include "driver/Analysis.h"
#include "driver/Project.h"
#include "semantic/Index.h"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace crucio {

/// Counted from 0. Editors count columns in units of UTF-16.
struct EditorPosition {
    uint32_t line = 0;
    uint32_t column = 0;
};

/// A program as it is right now in the editor, checked as far as possible.
struct View {
    std::shared_ptr<const ProjectGraph> project; ///< Null for files without one.
    std::string made; ///< The path of a file that exists only to import all others. Empty if there is none.
    Analysis analysis;
    Index index;

    /// The module that is read from a path. Null if there is none.
    const Module* find(const std::string& path) const;
};

/// The files that are open in the editor, and what they are a part of.
class Workspace {
public:
    bool countsInBytes = false; ///< Whether the editor counts columns in bytes instead.

    void open(const std::string& path, std::string text);
    void close(const std::string& path);
    bool isOpen(const std::string& path) const { return documents.contains(path); }
    /// Files changed that are not open.
    void forget() { views.clear(); }
    /// The folders that the editor shows. Their projects count even if none of their files is open.
    void addFolder(const std::string& path) { folders.insert(path); }
    void removeFolder(const std::string& path) { folders.erase(path); }
    std::vector<std::string> openPaths() const;

    /// The text of an open file, or of one on the disk. Nothing if it cannot be read.
    std::optional<std::string> textOf(const std::string& path) const;

    /// What a file is a part of. Null if it cannot be read.
    std::shared_ptr<const View> viewOf(const std::string& path);
    /// Everything that the open files and folders are a part of.
    std::vector<std::shared_ptr<const View>> allViews();

    /// The same for one file with another text, which is not kept. With
    /// `offset`, collects suggestions for the name that begins there.
    std::shared_ptr<const View> tryText(const std::string& path, const std::string& text, std::optional<uint32_t> offset);
    /// Looks at everything in a view again, with other texts for any number of files.
    std::shared_ptr<const View> tryTexts(const View& view, const std::map<std::string, std::string>& texts);

    /// Names for `import` that lead to the modules of the project a file belongs to, and of the library.
    std::vector<std::string> importableModules(const std::string& path);

    /// The module of a view that the editor knows by this path. Null if there is none.
    const Module* moduleAt(const View& view, const std::string& path);
    /// The path that an editor can open. Files of the library are written to a folder for that.
    std::string pathOf(const Module& module);
    /// Whether a module is a part of the project that a view is about.
    static bool isOwn(const View& view, const Module& module);
    /// Whether the user can change a module, which may also belong to another open project.
    bool canChange(const View& view, const Module& module);

    uint32_t offsetOf(const SourceFile& file, EditorPosition position) const;
    EditorPosition positionOf(const SourceFile& file, uint32_t offset) const;

private:
    std::map<std::string, std::string> documents; ///< By path.
    std::set<std::string> folders;
    std::map<std::string, std::shared_ptr<const View>> views; ///< By their first file.
    struct KnownProject {
        std::filesystem::file_time_type changed;
        std::shared_ptr<const ProjectGraph> graph; ///< The last one that could be read. May be null.
    };
    std::map<std::string, KnownProject> projects;
    std::optional<Options> usual; ///< What does not depend on the file.
    std::string libraryFolder; ///< Empty until it is needed.

    /// How a file is looked at.
    struct Entry {
        std::string source; ///< The first file.
        std::string text;   ///< Of the first file, if it exists only here.
        std::shared_ptr<const ProjectGraph> project;
    };
    Entry entryOf(const std::string& path, bool isAlone);
    Entry entryOfProject(std::shared_ptr<const ProjectGraph> graph) const;
    std::shared_ptr<const View> viewOf(const Entry& entry, const std::string& path);
    std::vector<std::shared_ptr<const ProjectGraph>> openProjects();
    void forgetFile(const std::string& path);
    std::shared_ptr<const ProjectGraph> projectOf(const std::string& path);
    std::vector<std::string> modulesOf(const ProjectGraph& graph) const;
    const std::string& folderOfLibrary();
    std::shared_ptr<View> check(const Entry& entry, const std::map<std::string, std::string>& texts, const std::string& path,
                                std::optional<uint32_t> offset);
};

} // namespace crucio
