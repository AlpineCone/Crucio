#include "driver/Build.h"

#include "backend/DebugMap.h"
#include "backend/Linker.h"
#include "c/ExportHeader.h"
#include "driver/Analysis.h"
#include "driver/Files.h"
#include "driver/Project.h"

#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>

#include <algorithm>
#include <iostream>
#include <optional>
#include <set>

namespace crucio {

namespace {

/// Whether the name of a file has one of these endings.
bool isOneOf(const std::string& path, std::initializer_list<llvm::StringRef> endings) {
    return std::ranges::contains(endings, llvm::sys::path::extension(path));
}

/// Reads the arguments of a command. Without a Crucio file, they are for a
/// project. `runs` tells that what follows the file is for the program.
bool parseOptions(const std::vector<std::string>& arguments, bool runs, Options& options) {
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::string& argument = arguments[i];
        const auto rest = [&](size_t first) {
            return std::vector<std::string>(arguments.begin() + static_cast<ptrdiff_t>(first), arguments.end());
        };
        if (argument == "--" && runs) {
            options.programArguments = rest(i + 1);
            break;
        }
        if (!argument.starts_with("-") || argument == "-") {
            if (options.source.empty() && !argument.ends_with(".cru") && !isCSource(argument) && !argument.contains('.')) {
                if (runs) {
                    options.programArguments = rest(i);
                    break;
                }
                options.outputNames.push_back(argument);
                continue;
            }
            if (isCSource(argument)) {
                options.cSources.push_back(argument);
                continue;
            }
            if (isOneOf(argument, {".o", ".a", ".so", ".dylib", ".obj", ".lib"})) {
                options.objects.push_back(argument);
                continue;
            }
            if (options.source.empty()) {
                options.source = argument;
                if (runs) {
                    options.programArguments = rest(i + 1);
                    break;
                }
                continue;
            }
            return fail("a program starts with one Crucio file, which imports the others");
        }
        if (argument == "--debug-info") {
            options.target.hasDebugInfo = true;
            continue;
        }
        if (argument == "--find-races") {
            options.target.findsRaces = true;
            options.target.hasDebugInfo = true; // The report shows places in the code.
            continue;
        }
        if (argument == "--self-contained") {
            options.isSelfContained = true;
            continue;
        }
        if (argument == "--library" && options.target.runsTests) {
            options.testsLibrary = true;
            continue;
        }
        if (argument == "--emit-llvm" && !runs) {
            options.writesLlvm = true;
            options.hasFileOptions = true;
            continue;
        }
        if (argument == "--no-console" && !options.target.runsTests) {
            options.hasConsole = false;
            continue;
        }
        if (argument.starts_with("-l") && argument.size() > 2) {
            options.libraries.push_back(argument.substr(2));
            continue;
        }
        if ((argument.starts_with("-I") || argument.starts_with("-D")) && argument.size() > 2) {
            (argument[1] == 'I' ? options.includePaths : options.defines).push_back(argument.substr(2));
            continue;
        }
        // The other options have a value, as `--name value` or `--name=value`.
        const size_t equals = argument.find('=');
        const std::string name = argument.substr(0, equals);
        const bool isKnown = name == "-o" || name == "--mode" || name == "--kind" || name == "--target" ||
                             name == "--sysroot" || name == "--header" || name == "--linker-script" || name == "--runner" ||
                             name == "--project" || name == "--framework";
        if (!isKnown || (!runs && name == "--runner") || (runs && (name == "-o" || name == "--kind" || name == "--header"))) {
            return fail("unknown option '" + argument + "'");
        }
        if (equals == std::string::npos && i + 1 == arguments.size()) {
            return fail("'" + name + "' needs a value");
        }
        const std::string value = equals != std::string::npos ? argument.substr(equals + 1) : arguments[++i];
        options.hasFileOptions |= name == "-o" || name == "--header" || name == "--kind" || name == "--linker-script";
        if (name == "-o") {
            options.output = value;
        } else if (name == "--project") {
            options.projectFolder = value;
        } else if (name == "--header") {
            options.header = value;
        } else if (name == "--target") {
            options.target.triple = fullTriple(value);
            options.targetName = value;
        } else if (name == "--framework") {
            options.frameworks.push_back(value);
        } else if (name == "--sysroot") {
            options.sysroot = value;
        } else if (name == "--linker-script") {
            options.linkerScript = value;
        } else if (name == "--runner") {
            options.runner = value;
        } else if (name == "--mode") {
            if (value == "debug") {
                options.target.mode = BuildMode::Debug;
            } else if (value == "release-safe") {
                options.target.mode = BuildMode::ReleaseSafe;
            } else if (value == "release-fast") {
                options.target.mode = BuildMode::ReleaseFast;
            } else {
                return fail("the mode is debug, release-safe or release-fast, not '" + value + "'");
            }
        } else if (value == "object") {
            options.target.kind = OutputKind::Object;
        } else if (value == "static-library") {
            options.target.kind = OutputKind::StaticLibrary;
        } else if (value == "shared-library") {
            options.target.kind = OutputKind::SharedLibrary;
        } else if (value != "executable") {
            return fail("the kind is executable, static-library, shared-library or object, not '" + value + "'");
        }
    }
    if (options.testsLibrary) {
        if (!options.source.empty() || !options.projectFolder.empty()) {
            return fail("'--library' is for the standard library alone");
        }
        options.source = "library.cru";
    }
    if (options.source.empty()) {
        if (options.hasFileOptions || !options.cSources.empty() || !options.objects.empty()) {
            return fail("no Crucio file given; for a project, all of this belongs in 'project.cru'");
        }
        return true;
    }
    if (!options.outputNames.empty() || !options.projectFolder.empty()) {
        return fail("give either a Crucio file or names from a project");
    }
    if (const llvm::Triple triple(tripleOf(options)); !options.linkerScript.empty() && !triple.isOSBinFormatELF()) {
        return fail("linker scripts are only for Linux and for programs without an operating system");
    }
    if ((options.target.kind == OutputKind::Object || options.writesLlvm) &&
        !(options.cSources.empty() && options.objects.empty() && options.libraries.empty())) {
        return fail("C files and libraries cannot be part of one object file");
    }
    if (!options.header.empty() && !options.makesLibrary()) {
        return fail("'--header' is only for libraries");
    }
    if (options.target.kind == OutputKind::StaticLibrary) {
        const auto isLibrary = [](const std::string& path) { return isOneOf(path, {".a", ".so", ".dylib", ".lib"}); };
        if (!options.libraries.empty() || std::ranges::any_of(options.objects, isLibrary)) {
            return fail("a static library cannot contain other libraries; name them where the program is linked");
        }
    }
    chooseLibrary(options);
    return true;
}

/// Writes the C header of a library.
bool writeHeader(const Options& options, const Program& program) {
    const std::string text = makeExportHeader(program, options.header);
    if (text.empty()) {
        return fail("this library would be empty: mark what it offers with 'pub extern \"C\"'");
    }
    std::error_code failure;
    llvm::raw_fd_ostream stream(options.header, failure, llvm::sys::fs::OF_Text);
    if (failure) {
        return fail("cannot write '" + options.header + "': " + failure.message());
    }
    stream << text;
    return true;
}

/// The name of a file with what each system adds to it.
std::string fileName(const std::string& name, const Options& options, const llvm::Triple& triple) {
    const bool isWindows = triple.isOSWindows();
    switch (options.target.kind) {
    case OutputKind::Executable: break;
    case OutputKind::Object: return name + (isWindows ? ".obj" : ".o");
    case OutputKind::StaticLibrary: return isWindows ? name + ".lib" : "lib" + name + ".a";
    case OutputKind::SharedLibrary: return isWindows ? name + ".dll" : "lib" + name + (triple.isOSDarwin() ? ".dylib" : ".so");
    }
    return name + (isWindows ? ".exe" : "");
}

/// The name of the output if the command does not give one.
std::string defaultOutput(const Options& options, const llvm::Triple& triple) {
    const std::string name = llvm::sys::path::stem(options.source).str();
    return options.writesLlvm ? name + ".ll" : fileName(name, options, triple);
}

/// Where the C header goes: `libshapes.so` gets `shapes.h` next to it.
std::string defaultHeader(const std::string& output, const llvm::Triple& triple) {
    llvm::StringRef name = llvm::sys::path::stem(output);
    if (!triple.isOSWindows()) {
        name.consume_front("lib");
    }
    llvm::SmallString<256> path = llvm::sys::path::parent_path(output);
    llvm::sys::path::append(path, name + ".h");
    return std::string(path);
}

/// A name for the module of a test that is the same in all outputs.
std::string testedName(const Function* test) { return test->file->path() + " " + test->module->name; }

/// Builds one program. `options.output` must be set.
bool compile(Options& options, Analysis& analysis) {
    if (!analyze(options, analysis)) {
        return false;
    }
    if (options.target.runsTests) {
        std::vector<Function*>& tests = analysis.program.tests;
        std::erase_if(tests, [&](const Function* one) { return options.testedModules.contains(testedName(one)); });
        for (const Function* one : tests) {
            options.testedModules.insert(testedName(one));
        }
        options.hasTests = !tests.empty();
        if (!options.hasTests) {
            return false;
        }
    }
    const Program& program = analysis.program;
    if (options.target.kind == OutputKind::Executable && !options.writesLlvm && !options.target.runsTests && program.main == nullptr &&
        program.target.hasSystem()) {
        return fail("'" + options.source + "' has no function 'main'");
    }
    if (!program.target.hasSystem()) {
        if (options.target.runsTests) {
            return fail("tests need an operating system");
        }
        if (options.target.kind == OutputKind::SharedLibrary) {
            return fail("a shared library needs an operating system");
        }
        if (options.target.mode != BuildMode::ReleaseFast && program.trapHandler == nullptr) {
            return fail("without an operating system, the program has to say what happens after a mistake, with a function such as "
                        "'@trapHandler never onTrap(TrapInfo info) { while (true) { } }'");
        }
    }
    if (options.isSelfContained) {
        if (options.target.kind == OutputKind::SharedLibrary && llvm::Triple(tripleOf(options)).isOSLinux()) {
            return fail("a shared library uses the C library of the system, so give the folder where that is with '--sysroot'");
        }
        if (std::ranges::any_of(options.cSources, isCppSource)) {
            return fail("C++ files need the C++ library of the system, so give the folder where that is with '--sysroot'");
        }
    }
    if (options.makesLibrary() && !writeHeader(options, program)) {
        return false;
    }

    std::string problem;
    const std::unique_ptr<llvm::TargetMachine> target = createTarget(options.target, problem);
    if (target == nullptr) {
        return fail(problem);
    }
    llvm::LLVMContext context;
    const MakeBridges makeBridges = [&](const std::string& text, bool usesHeaders, std::string& message) {
        return analysis.headers->makeBridges(context, options.target.mode != BuildMode::Debug, text, usesHeaders, message);
    };
    const std::unique_ptr<llvm::Module> module =
        generate(program, context, makeBridges, *target, options.target, problem);
    if (module == nullptr) {
        return fail("this is a bug in the compiler: " + problem);
    }

    if (options.writesLlvm) {
        std::error_code failure;
        llvm::raw_fd_ostream stream(options.output, failure, llvm::sys::fs::OF_Text);
        if (failure) {
            return fail("cannot write '" + options.output + "': " + failure.message());
        }
        module->print(stream, nullptr);
        return true;
    }
    if (options.target.findsRaces && (!target->getTargetTriple().isOSLinux() || options.isSelfContained)) {
        return fail("'--find-races' works only on Linux, and together with the C library of the system");
    }
    if (options.target.kind == OutputKind::Object) {
        return writeObject(*module, *target, options.output, problem) || fail(problem);
    }

    LinkOptions linking;
    // One for the Crucio code, one for each C file, and one for the runtime.
    const bool needsRuntime = target->getTargetTriple().isWindowsMSVCEnvironment() || !program.target.hasSystem() ||
                              (target->getTargetTriple().isMacOSX() && !(options.cSources.empty() && options.objects.empty()));
    const bool hasDebugger = options.target.debugMap != nullptr;
    const size_t made = 1 + options.cSources.size() + (needsRuntime ? 1 : 0) + (hasDebugger ? 1 : 0);
    const llvm::scope_exit cleanup([&] {
        for (size_t i = 0; i < made && i < linking.objects.size(); ++i) {
            llvm::sys::fs::remove(linking.objects[i]);
        }
    });
    for (size_t i = 0; i < made; ++i) {
        llvm::SmallString<128> object;
        if (const std::error_code failure = llvm::sys::fs::createTemporaryFile("crucio", "o", object)) {
            return fail("cannot make a temporary file: " + failure.message());
        }
        linking.objects.emplace_back(object);
    }
    if (!writeObject(*module, *target, linking.objects[0], problem)) {
        return fail(problem);
    }
    for (size_t i = 0; i < options.cSources.size(); ++i) {
        const std::string& source = options.cSources[i];
        std::string messages;
        const bool isGood = compileC(source, cOptions(options), options.target, linking.objects[i + 1], messages);
        std::cerr << messages;
        if (!isGood) {
            return fail("'" + source + "' could not be compiled");
        }
        linking.usesCpp |= isCppSource(source);
    }
    if (needsRuntime) {
        std::string messages;
        if (!compileRuntime(cOptions(options), linking.objects[1 + options.cSources.size()], messages)) {
            return fail("the runtime could not be compiled\n" + messages);
        }
    }
    if (hasDebugger) {
        std::string messages;
        if (!compileDebugger(cOptions(options), linking.objects.back(), messages)) {
            return fail("the debugger could not be compiled\n" + messages);
        }
    }
    linking.objects.insert(linking.objects.end(), options.objects.begin(), options.objects.end());
    if (options.target.kind == OutputKind::StaticLibrary) {
        const std::string ending = target->getTargetTriple().isOSWindows() ? ".obj" : ".o";
        std::vector<std::pair<std::string, std::string>> members;
        for (size_t i = 0; i < linking.objects.size(); ++i) {
            const std::string name = i == 0                              ? llvm::sys::path::stem(options.source).str() + ending
                                     : i <= options.cSources.size() ? llvm::sys::path::filename(options.cSources[i - 1]).str() + ending
                                     : i < made                          ? "crucioRuntime" + ending
                                                                         : llvm::sys::path::filename(linking.objects[i]).str();
            members.emplace_back(name, linking.objects[i]);
        }
        return makeArchive(members, options.output, target->getTargetTriple(), problem) ||
               fail("cannot write '" + options.output + "': " + problem);
    }
    linking.isSelfContained = options.isSelfContained;
    linking.findsRaces = options.target.findsRaces;
    linking.isShared = options.target.kind == OutputKind::SharedLibrary;
    linking.libraries = options.libraries;
    linking.frameworks = options.frameworks;
    linking.hasConsole = options.hasConsole || options.target.runsTests;
    if (!target->getTargetTriple().isOSWindows() && program.target.hasSystem()) {
        linking.libraries.push_back("m");
    }
    linking.output = options.output;
    linking.sysroot = options.sysroot;
    linking.script = options.linkerScript;
    linking.keepsDebugInfo = options.target.mode == BuildMode::Debug || options.target.hasDebugInfo;
    return link(linking, target->getTargetTriple(), problem) || fail("linking failed\n" + problem);
}

/// Prints how to get a project if there is none.
bool compile(Options& options) {
    Analysis analysis;
    return compile(options, analysis);
}

bool openProject(const Options& options, const TargetOptions& target, ProjectGraph& graph) {
    const std::filesystem::path start = options.projectFolder.empty() ? "." : options.projectFolder;
    const std::optional<std::filesystem::path> folder = findProject(start);
    if (!folder) {
        return fail("give a Crucio file, or go to a folder with a 'project.cru'; 'crucio create <name>' makes one");
    }
    return loadProject(*folder, target, graph);
}

/// The options for one output of a project.
Options optionsFor(const Options& options, const ProjectGraph& graph, const ProjectOutput& output) {
    Options made = options;
    made.source = output.source;
    made.package = &graph.packages[0];
    made.target.kind = output.kind;
    made.linkerScript = output.linkerScript;
    const auto append = [](std::vector<std::string>& all, const std::vector<std::string>& more) { all.insert(all.end(), more.begin(), more.end()); };
    append(made.includePaths, graph.includeFolders);
    append(made.defines, graph.definitions);
    if (output.kind == OutputKind::Object && !options.target.runsTests) {
        chooseLibrary(made);
        return made; // It has only the Crucio code.
    }
    const bool canLink = output.kind != OutputKind::StaticLibrary || options.target.runsTests;
    for (const std::vector<std::string>* files : {&output.files, &graph.files}) {
        for (const std::string& file : *files) {
            if (isCSource(file)) {
                made.cSources.push_back(file);
            } else if (canLink || isOneOf(file, {".o", ".obj"})) {
                made.objects.push_back(file);
            }
        }
    }
    if (canLink) {
        append(made.libraries, output.libraries);
        append(made.libraries, graph.libraries);
        append(made.frameworks, output.frameworks);
        append(made.frameworks, graph.frameworks);
        made.hasConsole = made.hasConsole && output.hasConsole;
    } else {
        made.libraries.clear();
    }
    chooseLibrary(made);
    return made;
}

/// Builds one output, below the folder `build` of the project.
bool buildOutput(Options& made, const ProjectGraph& graph, const ProjectOutput& output, Analysis& analysis) {
    const llvm::Triple triple(tripleOf(made));
    std::filesystem::path folder = graph.project.folder / "build";
    if (!made.targetName.empty()) {
        folder /= made.targetName;
    }
    folder /= made.target.debugMap != nullptr           ? "debugger"
              : made.target.mode == BuildMode::Debug ? "debug" : made.target.mode == BuildMode::ReleaseSafe ? "release-safe" : "release-fast";
    std::error_code failure;
    std::filesystem::create_directories(folder, failure);
    if (failure) {
        return fail("cannot make the folder '" + folder.string() + "': " + failure.message());
    }
    made.output = (folder / fileName(output.name, made, triple)).generic_string();
    if (made.makesLibrary()) {
        made.header = defaultHeader(made.output, triple);
    }
    return compile(made, analysis);
}

bool buildOutput(Options& made, const ProjectGraph& graph, const ProjectOutput& output) {
    Analysis analysis;
    return buildOutput(made, graph, output, analysis);
}

int buildProject(const Options& options) {
    std::vector<std::string> targets = {options.targetName};
    if (options.targetName.empty()) {
        ProjectGraph graph;
        if (!openProject(options, options.target, graph)) {
            return 1;
        }
        if (!graph.project.targets.empty()) {
            targets = graph.project.targets;
        }
    }
    bool isGood = true;
    std::set<std::string> found;
    for (const std::string& target : targets) {
        Options aimed = options;
        aimed.targetName = target;
        aimed.target.triple = fullTriple(target);
        ProjectGraph graph;
        if (!openProject(options, aimed.target, graph)) {
            return 1;
        }
        for (const ProjectOutput& output : graph.project.outputs) {
            if (!options.outputNames.empty() && !std::ranges::contains(options.outputNames, output.name)) {
                continue;
            }
            found.insert(output.name);
            Options made = optionsFor(aimed, graph, output);
            if (!buildOutput(made, graph, output)) {
                isGood = false;
                continue;
            }
            std::error_code failure;
            const std::filesystem::path shown = std::filesystem::proximate(made.output, failure);
            std::cout << "built " << (failure ? made.output : shown.generic_string()) << "\n";
        }
    }
    for (const std::string& name : options.outputNames) {
        if (!found.contains(name)) {
            isGood = fail("the project has no output '" + name + "'");
        }
    }
    return isGood ? 0 : 1;
}

} // namespace

bool checkProject() {
    const Options options;
    ProjectGraph graph;
    if (!openProject(options, options.target, graph)) {
        return false;
    }
    bool isGood = true;
    for (const ProjectOutput& output : graph.project.outputs) {
        Analysis analysis;
        isGood &= analyze(optionsFor(options, graph, output), analysis);
    }
    return isGood;
}

bool checkProgram(const std::string& path) {
    Options options;
    options.source = path;
    chooseLibrary(options);
    Analysis analysis;
    return analyze(options, analysis);
}

/// Whether the program runs here, directly or with the emulator that was named.
enum class Running { Possible, OtherSystem, NoRunner };

/// Gives the file to start in `program`, and what must stand in front of the
/// arguments in `command` if that is an emulator.
Running findRunner(const Options& options, std::string& program, std::vector<llvm::StringRef>& command) {
    program = options.output;
    if (options.runner.empty()) {
        const llvm::Triple own(llvm::sys::getDefaultTargetTriple());
        const llvm::Triple triple(tripleOf(options));
        return triple.getArch() == own.getArch() && triple.getOS() == own.getOS() ? Running::Possible : Running::OtherSystem;
    }
    const llvm::ErrorOr<std::string> found = llvm::sys::findProgramByName(options.runner);
    if (!found) {
        fail("'" + options.runner + "' was not found");
        return Running::NoRunner;
    }
    program = *found;
    command = {options.runner};
    return Running::Possible;
}

/// How many tests were good and bad. Nothing if they could not be run.
struct TestCount {
    size_t good = 0;
    size_t bad = 0;
};

std::optional<TestCount> runTests(Options& options) {
    options.target.kind = OutputKind::Executable;
    llvm::SmallString<128> path;
    llvm::SmallString<128> progress;
    if (llvm::sys::fs::createTemporaryFile("crucio-test", llvm::Triple(tripleOf(options)).isOSWindows() ? "exe" : "", path) ||
        llvm::sys::fs::createTemporaryFile("crucio-test", "txt", progress)) {
        fail("cannot make a temporary file");
        return std::nullopt;
    }
    const llvm::scope_exit cleanup([&] {
        llvm::sys::fs::remove(path);
        llvm::sys::fs::remove(progress);
    });
    options.output = std::string(path);
    if (!compile(options)) {
        return options.hasTests ? std::nullopt : std::optional(TestCount());
    }
    std::string program;
    std::vector<llvm::StringRef> before;
    if (const Running running = findRunner(options, program, before); running != Running::Possible) {
        if (running == Running::OtherSystem) {
            fail("the tests are for another system, so name an emulator with '--runner'");
        }
        return std::nullopt;
    }

    // A test that stops the program is known from the file with the progress.
    // The program is started again then for the tests behind that one.
    TestCount count;
    size_t first = 0;
    while (true) {
        std::string problem;
        const std::string start = std::to_string(first);
        std::vector<llvm::StringRef> command = before;
        command.insert(command.end(), {options.output, start, progress});
        command.insert(command.end(), options.programArguments.begin(), options.programArguments.end());
        const int result = llvm::sys::ExecuteAndWait(program, command, std::nullopt, {}, 0, 0, &problem);
        std::string lines;
        if (!readSource(std::string(progress), lines)) {
            fail("the tests could not be run" + (problem.empty() ? "" : ": " + problem));
            return std::nullopt;
        }
        // "3" is a test that was started, and "3 1" one that ended well.
        count = {};
        std::optional<size_t> running;
        for (size_t at = 0; at < lines.size();) {
            const size_t end = std::min(lines.find('\n', at), lines.size());
            const llvm::StringRef line = llvm::StringRef(lines).slice(at, end);
            const auto [number, state] = line.split(' ');
            if (state.empty()) {
                count.bad += running.has_value() ? 1 : 0;
                size_t value = 0;
                running = number.getAsInteger(10, value) ? 0 : value;
            } else {
                running.reset();
                (state == "1" ? count.good : count.bad) += 1;
            }
            at = end + 1;
        }
        if (!running.has_value()) {
            if (result != 0) {
                fail("the program with the tests stopped" + (problem.empty() ? "" : ": " + problem));
                return std::nullopt;
            }
            break;
        }
        std::cerr << "the test stopped the program\n\n";
        first = *running + 1;
    }
    return count;
}

int test(const std::vector<std::string>& arguments) {
    Options options;
    options.target.runsTests = true;
    if (!parseOptions(arguments, true, options)) {
        return 2;
    }
    if (options.programArguments.size() > 1) {
        fail("there can be only one part of the names of the tests to run");
        return 2;
    }
    options.samples = options.testsLibrary ? SampleSource::Library : SampleSource::Project;
    std::vector<Options> programs = {options};
    ProjectGraph graph;
    if (options.source.empty() && !options.testsLibrary) {
        if (!openProject(options, options.target, graph)) {
            return 1;
        }
        programs.clear();
        for (const ProjectOutput& output : graph.project.outputs) {
            programs.push_back(optionsFor(options, graph, output));
        }
    }
    TestCount all;
    std::set<std::string> done;
    for (Options& program : programs) {
        program.testedModules = std::move(done);
        const std::optional<TestCount> count = runTests(program);
        if (!count) {
            return 1;
        }
        done = std::move(program.testedModules);
        all.good += count->good;
        all.bad += count->bad;
    }
    const size_t sum = all.good + all.bad;
    if (done.empty()) {
        fail((options.source.empty() ? "the project" : "'" + options.source + "' with what it imports") + " has no tests");
        return 1;
    }
    std::cout << sum << (sum == 1 ? " test, " : " tests, ") << all.bad << " failed\n";
    if (sum == 0) {
        fail("no test has '" + options.programArguments[0] + "' in its name");
        return 1;
    }
    return all.bad == 0 ? 0 : 1;
}

/// Starts the program that was built, and gives its exit code.
int runProgram(const Options& options) {
    std::string program;
    std::vector<llvm::StringRef> command;
    switch (findRunner(options, program, command)) {
    case Running::Possible: break;
    case Running::NoRunner: return 1;
    case Running::OtherSystem:
        std::cerr << "crucio: the program was built and not run, because it is for another system; '--runner' can name an emulator\n";
        return 0;
    }
    command.push_back(options.runner.empty() ? options.source : options.output);
    command.insert(command.end(), options.programArguments.begin(), options.programArguments.end());
    std::string problem;
    const int result = llvm::sys::ExecuteAndWait(program, command, std::nullopt, {}, 0, 0, &problem);
    if (result < 0) {
        // The shell reports a program that was stopped by a signal in this way.
        fail(problem.empty() ? "the program could not be run" : "the program stopped: " + problem);
        return 134;
    }
    return result;
}

/// Builds the program of a project that the arguments name, or the only one. Afterwards `options` has what was built.
bool buildProgram(Options& options, ProjectGraph& graph, Analysis& analysis) {
    if (!openProject(options, options.target, graph)) {
        return false;
    }
    std::vector<const ProjectOutput*> programs;
    for (const ProjectOutput& output : graph.project.outputs) {
        if (output.kind == OutputKind::Executable) {
            programs.push_back(&output);
        }
    }
    std::vector<std::string>& arguments = options.programArguments;
    const auto named = arguments.empty() ? programs.end() : std::ranges::find(programs, arguments[0], &ProjectOutput::name);
    if (named != programs.end()) {
        programs = {*named};
        arguments.erase(arguments.begin());
    }
    if (programs.size() != 1) {
        return fail(programs.empty() ? "the project builds no program" : "the project builds several programs, so give the name of one");
    }
    options = optionsFor(options, graph, *programs[0]);
    return buildOutput(options, graph, *programs[0], analysis);
}

int runProject(Options& options) {
    ProjectGraph graph;
    Analysis analysis;
    return buildProgram(options, graph, analysis) ? runProgram(options) : 1;
}

/// A new file for a program that is built only to run it.
bool makeTemporaryProgram(const llvm::Triple& triple, std::string& path) {
    llvm::SmallString<128> made;
    if (llvm::sys::fs::createTemporaryFile("crucio-run", triple.isOSWindows() ? "exe" : "", made)) {
        return fail("cannot make a temporary file");
    }
    path = std::string(made);
    return true;
}

int build(const std::vector<std::string>& arguments, bool runs) {
    Options options;
    if (!parseOptions(arguments, runs, options)) {
        return 2;
    }
    const llvm::Triple triple(tripleOf(options));
    if (options.source.empty()) {
        return runs ? runProject(options) : buildProject(options);
    }
    if (!runs) {
        if (options.output.empty()) {
            options.output = defaultOutput(options, triple);
            if (options.output == options.source) {
                fail("choose a name for the output with '-o'");
                return 2;
            }
        }
        if (options.makesLibrary() && options.header.empty()) {
            options.header = defaultHeader(options.output, triple);
        }
        return compile(options) ? 0 : 1;
    }

    if (!makeTemporaryProgram(triple, options.output)) {
        return 1;
    }
    const llvm::scope_exit cleanup([&] { llvm::sys::fs::remove(options.output); });
    return compile(options) ? runProgram(options) : 1;
}

struct DebuggedProgram::Parts {
    Options options;
    ProjectGraph graph;
    Analysis analysis;
    DebugMap map;
    bool isTemporary = false;
};

DebuggedProgram::DebuggedProgram() : parts(std::make_unique<Parts>()) {}

DebuggedProgram::~DebuggedProgram() {
    if (parts->isTemporary) {
        llvm::sys::fs::remove(parts->options.output);
    }
}

bool DebuggedProgram::build(const std::vector<std::string>& arguments) {
    Options& options = parts->options;
    if (!parseOptions(arguments, true, options)) {
        return false;
    }
    const llvm::Triple triple(tripleOf(options));
    if (options.target.mode != BuildMode::Debug || !options.targetName.empty()) {
        return fail("the debugger needs a program in debug mode, and for this system");
    }
    options.target.debugMap = &parts->map;
    if (options.source.empty()) {
        return buildProgram(options, parts->graph, parts->analysis);
    }
    parts->isTemporary = makeTemporaryProgram(triple, options.output);
    return parts->isTemporary && compile(options, parts->analysis);
}

const std::string& DebuggedProgram::path() const { return parts->options.output; }
const std::vector<std::string>& DebuggedProgram::arguments() const { return parts->options.programArguments; }
const Program& DebuggedProgram::program() const { return parts->analysis.program; }
const DebugMap& DebuggedProgram::map() const { return parts->map; }
const TargetOptions& DebuggedProgram::target() const { return parts->options.target; }

} // namespace crucio
