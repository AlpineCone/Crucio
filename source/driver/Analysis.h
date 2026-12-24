#pragma once

#include "backend/CodeGenerator.h"
#include "c/Compile.h"
#include "semantic/Checker.h"

#include <memory>
#include <set>
#include <string>
#include <vector>

namespace crucio {

/// What a command asks for.
struct Options {
    std::string source;
    std::vector<std::string> cSources;
    std::set<std::string> packageSources; ///< Those of them that belong to packages, whose warnings are not for the user.
    std::vector<std::string> objects; ///< Object files and libraries that exist already.
    std::string output;
    std::string header; ///< Where the C header of a library goes. Empty for next to it.
    std::string sysroot;
    bool isSelfContained = false; ///< Whether programs need nothing from the system, not even to be linked.
    bool loadsLibraries = false; ///< Whether it loads libraries of the system while it runs. See `Project` in std.projects.
    std::string linkerScript;
    std::string runner; ///< Runs a program for another system.
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks; ///< Only for macOS.
    bool hasConsole = true; ///< Only for Windows.
    std::vector<std::string> includePaths;
    std::vector<std::string> defines;
    std::vector<std::string> programArguments;
    std::vector<std::string> outputNames; ///< Of a project, to build only these.
    std::string projectFolder; ///< Empty for the one around the current folder.
    std::string targetName;    ///< As it was written.
    bool hasFileOptions = false; ///< Whether there is an option that a project has no use for.
    const Package* package = nullptr; ///< Knows where the imports lead. Null without a project.
    TargetOptions target;
    SampleSource samples = SampleSource::None; ///< Which code in documentation is a part of the tests.
    std::set<std::string> testedModules; ///< Modules whose tests ran already, as a part of another output.
    bool isForEditor = false; ///< Whether comments in C headers matter.
    bool testsLibrary = false; ///< Runs the code in the documentation of the standard library.
    bool hasTests = true; ///< Set by a build with tests.
    bool writesLlvm = false; ///< Instead of code for the machine.

    bool makesLibrary() const {
        return !writesLlvm && (target.kind == OutputKind::StaticLibrary || target.kind == OutputKind::SharedLibrary);
    }
};

/// Prints a problem that has no place in a file. Returns false.
bool fail(const std::string& message);

std::string tripleOf(const Options& options);

/// Fills in the parts of a target that `aarch64-linux` and similar leave out.
std::string fullTriple(const std::string& name);

/// Decides where the C library comes from, now that everything else is known.
void chooseLibrary(Options& options);

COptions cOptions(const Options& options);

/// Everything that is known about a program before code is made for it.
struct Analysis {
    ModuleSet set;
    Program program{64};
    std::unique_ptr<Headers> headers;
};

/// Reads the files of a program, and prepares for checking them. Returns false if
/// the first one cannot be read.
bool readProgram(const Options& options, const FileReader& read, Analysis& analysis);

/// Reads and checks a program, and prints its errors.
bool analyze(const Options& options, Analysis& analysis);

} // namespace crucio
