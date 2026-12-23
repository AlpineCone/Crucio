#include "driver/Build.h"

#include "backend/CodeGenerator.h"
#include "backend/Linker.h"
#include "c/Compile.h"
#include "c/ExportHeader.h"
#include "driver/Files.h"
#include "semantic/Checker.h"

#include <llvm/ADT/StringSwitch.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>

#include <algorithm>
#include <iostream>
#include <optional>

namespace crucio {

namespace {

struct Options {
    std::string source;
    std::vector<std::string> cSources;
    std::vector<std::string> objects; ///< Object files and libraries that exist already.
    std::string output;
    std::string header; ///< Where the C header of a library goes. Empty for next to it.
    std::string sysroot;
    std::string linkerScript;
    std::string runner; ///< Runs a program for another system.
    std::vector<std::string> libraries;
    std::vector<std::string> includePaths;
    std::vector<std::string> defines;
    std::vector<std::string> programArguments;
    TargetOptions target;
    bool writesLlvm = false; ///< Instead of code for the machine.

    bool makesLibrary() const {
        return !writesLlvm && (target.kind == OutputKind::StaticLibrary || target.kind == OutputKind::SharedLibrary);
    }
};

bool fail(const std::string& message) {
    std::cerr << "crucio: " << message << (message.ends_with('\n') ? "" : "\n");
    return false;
}

std::string tripleOf(const Options& options) {
    return options.target.triple.empty() ? llvm::sys::getDefaultTargetTriple()
                                         : llvm::Triple::normalize(options.target.triple);
}

/// Fills in the parts of a target that `aarch64-linux` and similar leave out.
std::string fullTriple(const std::string& name) {
    const auto [architecture, system] = llvm::StringRef(name).split('-');
    const std::string rest = llvm::StringSwitch<std::string>(system)
                                 .Case("linux", "-unknown-linux-gnu")
                                 .Case("macos", "-apple-macosx12.0")
                                 .Case("windows", "-pc-windows-msvc")
                                 .Case("none", "-unknown-none-elf")
                                 .Default("");
    return rest.empty() ? name : architecture.str() + rest;
}

/// Whether the name of a file has one of these endings.
bool isOneOf(const std::string& path, std::initializer_list<llvm::StringRef> endings) {
    return std::ranges::contains(endings, llvm::sys::path::extension(path));
}

bool parseOptions(const std::vector<std::string>& arguments, bool runs, Options& options) {
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::string& argument = arguments[i];
        if (!argument.starts_with("-") || argument == "-") {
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
                    options.programArguments.assign(arguments.begin() + static_cast<ptrdiff_t>(i) + 1,
                                                    arguments.end());
                    return true;
                }
                continue;
            }
            return fail("a program starts with one Crucio file, which imports the others");
        }
        if (argument == "--debug-info") {
            options.target.hasDebugInfo = true;
            continue;
        }
        if (argument == "--emit-llvm" && !runs) {
            options.writesLlvm = true;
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
                             name == "--sysroot" || name == "--header" || name == "--linker-script" || name == "--runner";
        if (!isKnown || (!runs && name == "--runner") || (runs && (name == "-o" || name == "--kind" || name == "--header"))) {
            return fail("unknown option '" + argument + "'");
        }
        if (equals == std::string::npos && i + 1 == arguments.size()) {
            return fail("'" + name + "' needs a value");
        }
        const std::string value = equals != std::string::npos ? argument.substr(equals + 1) : arguments[++i];
        if (name == "-o") {
            options.output = value;
        } else if (name == "--header") {
            options.header = value;
        } else if (name == "--target") {
            options.target.triple = fullTriple(value);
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
    if (options.source.empty()) {
        return fail("no Crucio file given");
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
    return true;
}

COptions cOptions(const Options& options) {
    return {tripleOf(options), options.sysroot, options.includePaths, options.defines};
}

/// Everything that is known about a program before code is made for it.
struct Analysis {
    ModuleSet set;
    Program program{64};
    std::unique_ptr<Headers> headers;
};

/// Reads and checks a program, and prints its errors.
bool analyze(const Options& options, Analysis& analysis) {
    if (!loadModules(options.source, readSource, analysis.set)) {
        return fail("cannot read '" + options.source + "'");
    }
    const llvm::Triple triple(tripleOf(options));
    analysis.program.hasFloat128 = triple.isOSLinux();
    analysis.program.target = {.operatingSystem = triple.isOSDarwin() ? "MacOs" : triple.isOSWindows() ? "Windows"
                                                  : hasNoSystem(triple)  ? "None"
                                                                         : "Linux",
                               .architecture = triple.isAArch64() ? "Arm64" : "X64",
                               .buildMode = options.target.mode == BuildMode::Debug         ? "Debug"
                                       : options.target.mode == BuildMode::ReleaseSafe ? "ReleaseSafe"
                                                                                       : "ReleaseFast"};
    analysis.headers = std::make_unique<Headers>(cOptions(options), analysis.program);
    // Broken syntax would only lead to more errors about the same places.
    if (!analysis.set.hasSyntaxErrors()) {
        analysis.headers->read(analysis.set);
        check(analysis.set, *analysis.headers, analysis.program);
    }
    std::cerr << analysis.set.render();
    return !analysis.set.hasErrors();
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

/// The name of the output if the command does not give one.
std::string defaultOutput(const Options& options, const llvm::Triple& triple) {
    const std::string name = llvm::sys::path::stem(options.source).str();
    if (options.writesLlvm) {
        return name + ".ll";
    }
    const bool isWindows = triple.isOSWindows();
    switch (options.target.kind) {
    case OutputKind::Executable: break;
    case OutputKind::Object: return name + (isWindows ? ".obj" : ".o");
    case OutputKind::StaticLibrary: return isWindows ? name + ".lib" : "lib" + name + ".a";
    case OutputKind::SharedLibrary: return isWindows ? name + ".dll" : "lib" + name + (triple.isOSDarwin() ? ".dylib" : ".so");
    }
    return name + (isWindows ? ".exe" : "");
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

/// Builds one program. `options.output` must be set.
bool compile(const Options& options) {
    Analysis analysis;
    if (!analyze(options, analysis)) {
        return false;
    }
    const Program& program = analysis.program;
    if (options.target.runsTests && program.tests.empty()) {
        return fail("'" + options.source + "' and what it imports have no tests");
    }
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
    if (options.target.kind == OutputKind::Object) {
        return writeObject(*module, *target, options.output, problem) || fail(problem);
    }

    LinkOptions linking;
    // One for the Crucio code, one for each C file, and one for the runtime.
    const bool needsRuntime = target->getTargetTriple().isWindowsMSVCEnvironment() || !program.target.hasSystem();
    const size_t made = 1 + options.cSources.size() + (needsRuntime ? 1 : 0);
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
        if (!compileRuntime(cOptions(options), linking.objects.back(), messages)) {
            return fail("the runtime could not be compiled\n" + messages);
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
    linking.isShared = options.target.kind == OutputKind::SharedLibrary;
    linking.libraries = options.libraries;
    if (!target->getTargetTriple().isOSWindows() && program.target.hasSystem()) {
        linking.libraries.push_back("m");
    }
    linking.output = options.output;
    linking.sysroot = options.sysroot;
    linking.script = options.linkerScript;
    linking.keepsDebugInfo = options.target.mode == BuildMode::Debug || options.target.hasDebugInfo;
    return link(linking, target->getTargetTriple(), problem) || fail("linking failed\n" + problem);
}

} // namespace

bool checkProgram(const std::string& path) {
    Options options;
    options.source = path;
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

int test(const std::vector<std::string>& arguments) {
    Options options;
    if (!parseOptions(arguments, true, options)) {
        return 2;
    }
    if (options.programArguments.size() > 1) {
        fail("after the file there can be a part of the names of the tests to run");
        return 2;
    }
    options.target.runsTests = true;
    llvm::SmallString<128> path;
    llvm::SmallString<128> progress;
    if (llvm::sys::fs::createTemporaryFile("crucio-test", llvm::Triple(tripleOf(options)).isOSWindows() ? "exe" : "", path) ||
        llvm::sys::fs::createTemporaryFile("crucio-test", "txt", progress)) {
        fail("cannot make a temporary file");
        return 1;
    }
    const llvm::scope_exit cleanup([&] {
        llvm::sys::fs::remove(path);
        llvm::sys::fs::remove(progress);
    });
    options.output = std::string(path);
    if (!compile(options)) {
        return 1;
    }
    std::string program;
    std::vector<llvm::StringRef> before;
    if (const Running running = findRunner(options, program, before); running != Running::Possible) {
        if (running == Running::OtherSystem) {
            fail("the tests are for another system, so name an emulator with '--runner'");
        }
        return 1;
    }

    // A test that stops the program is known from the file with the progress.
    // The program is started again then for the tests behind that one.
    size_t good = 0;
    size_t bad = 0;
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
            return 1;
        }
        // "3" is a test that was started, and "3 1" one that ended well.
        good = 0;
        bad = 0;
        std::optional<size_t> running;
        for (size_t at = 0; at < lines.size();) {
            const size_t end = std::min(lines.find('\n', at), lines.size());
            const llvm::StringRef line = llvm::StringRef(lines).slice(at, end);
            const auto [number, state] = line.split(' ');
            if (state.empty()) {
                bad += running.has_value() ? 1 : 0;
                size_t value = 0;
                running = number.getAsInteger(10, value) ? 0 : value;
            } else {
                running.reset();
                (state == "1" ? good : bad) += 1;
            }
            at = end + 1;
        }
        if (!running.has_value()) {
            if (result != 0) {
                fail("the program with the tests stopped" + (problem.empty() ? "" : ": " + problem));
                return 1;
            }
            break;
        }
        std::cerr << "the test stopped the program\n\n";
        first = *running + 1;
    }
    std::cout << good + bad << (good + bad == 1 ? " test, " : " tests, ") << bad << " failed\n";
    if (good + bad == 0) {
        fail("no test has '" + options.programArguments[0] + "' in its name");
        return 1;
    }
    return bad == 0 ? 0 : 1;
}

int build(const std::vector<std::string>& arguments, bool runs) {
    Options options;
    if (!parseOptions(arguments, runs, options)) {
        return 2;
    }
    const llvm::Triple triple(tripleOf(options));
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

    llvm::SmallString<128> path;
    if (llvm::sys::fs::createTemporaryFile("crucio-run", triple.isOSWindows() ? "exe" : "", path)) {
        fail("cannot make a temporary file");
        return 1;
    }
    const llvm::scope_exit cleanup([&] { llvm::sys::fs::remove(path); });
    options.output = std::string(path);
    if (!compile(options)) {
        return 1;
    }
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

} // namespace crucio
