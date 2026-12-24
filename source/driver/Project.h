#pragma once

#include "backend/CodeGenerator.h"
#include "driver/Analysis.h"

#include <deque>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace crucio {

/// The types of `library/std/projects.cru`, with the defaults filled in. All
/// paths are ready to be used.
struct ProjectOutput {
    std::string name;
    OutputKind kind = OutputKind::Executable;
    std::string source;
    std::vector<std::string> files;
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks;
    bool hasConsole = true;
    std::string linkerScript;
};
struct ProjectDependency {
    std::string name;
    std::string git;
    std::string version;
    std::string path;
};
struct Project {
    std::filesystem::path folder;
    std::string name;
    std::string version;
    std::filesystem::path sourceFolder;
    std::vector<ProjectOutput> outputs;
    std::vector<ProjectDependency> dependencies;
    std::vector<std::string> targets;
    std::vector<std::string> files;
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks;
    std::vector<std::string> includeFolders;
    std::vector<std::string> definitions;
    bool loadsLibraries = false;
};

/// The folder with `project.cru` that a folder belongs to, if there is one.
std::optional<std::filesystem::path> findProject(const std::filesystem::path& start);

/// Reads `project.cru` for one target, and prints what is wrong with it.
bool readProject(const std::filesystem::path& folder, const TargetOptions& target, Project& project);

/// A project with everything it uses.
struct ProjectGraph {
    Project project;
    std::deque<Package> packages; ///< The first one is the project.
    // Those of the project and of all packages.
    std::vector<std::string> files;
    std::set<std::string> packageFiles; ///< Those of `files` that belong to packages.
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks;
    std::vector<std::string> includeFolders;
    std::vector<std::string> definitions;
    bool loadsLibraries = false; ///< Whether any of them does.
};

/// Reads a project, gets the packages it needs, and checks them against
/// `project.lock`. Prints what goes wrong.
bool loadProject(const std::filesystem::path& folder, const TargetOptions& target, ProjectGraph& graph);

} // namespace crucio
