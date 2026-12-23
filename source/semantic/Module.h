#pragma once

#include "syntax/Parser.h"

#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace crucio {

/// Where the modules of a project or of something it uses are.
struct Package {
    std::string name;             ///< Different for each. Empty for the project that is built.
    std::string mainModule{};     ///< What an import of the whole package means.
    std::filesystem::path folder; ///< Of its Crucio files.
    std::map<std::string, const Package*, std::less<>> dependencies{};
};

/// One parsed file of a program.
struct Module {
    std::string name; ///< As it is imported: `app.model.user`, or as it is written for a C header.
    bool isLibrary = false;    ///< Whether the compiler brings it along.
    bool isHeader = false;     ///< A C header, which has nothing of what follows.
    std::string headerPath{};  ///< Empty if the header is one of the system.
    std::unique_ptr<SourceFile> file;
    Diagnostics diagnostics;
    SyntaxTree tree;
    bool hasSyntaxErrors = false;
    /// The modules it imports. Null after an import that failed.
    std::map<const Node*, Module*> imports;
    Module* testing = nullptr; ///< `std.testing` if it has tests.
    const Package* package = nullptr;
    Module* projects = nullptr; ///< `std.projects` if this is a project file.
    bool isSample = false; ///< Code in the documentation of another module.
};

/// Reads a file. Returns false if that is not possible.
using FileReader = std::function<bool(const std::string& path, std::string& text)>;

/// All files of a program, found by following the imports of the first one.
struct ModuleSet {
    std::deque<Module> modules; ///< The first one is where the program starts.
    std::deque<Module> headers;
    Package own; ///< Where the imports lead when there is no project.
    Module core; ///< What every module can use without an import.

    bool hasErrors() const;
    bool hasSyntaxErrors() const;
    /// The errors and warnings of all files.
    std::string render() const;
};

/// Which modules bring along the code in their documentation, as modules of their own.
enum class SampleSource { None, Project, Library };

/// Parses a file and everything it imports. The names in an import are folders
/// and a file below the folder of the first file, or of its package. Returns false if the first
/// file cannot be read. Errors in the files are in their diagnostics.
bool loadModules(const std::string& path, const FileReader& read, ModuleSet& set, const Package* package = nullptr,
                 SampleSource samples = SampleSource::None);

/// The text of a file that imports the whole standard library.
std::string importWholeLibrary();

} // namespace crucio
