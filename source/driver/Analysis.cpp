#include "driver/Analysis.h"

#include "backend/Linker.h"
#include "c/SystemLibrary.h"
#include "driver/Files.h"

#include <llvm/ADT/StringSwitch.h>
#include <llvm/TargetParser/Host.h>

#include <iostream>

namespace crucio {

bool fail(const std::string& message) {
    std::cerr << "crucio: " << message << (message.ends_with('\n') ? "" : "\n");
    return false;
}

std::string tripleOf(const Options& options) {
    return options.target.triple.empty() ? llvm::sys::getDefaultTargetTriple()
                                         : llvm::Triple::normalize(options.target.triple);
}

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

void chooseLibrary(Options& options) {
    llvm::Triple triple(tripleOf(options));
    if (!hasOwnLibrary(triple) || !options.sysroot.empty()) {
        return;
    }
    const bool isMade = options.target.kind == OutputKind::Executable || (!triple.isOSLinux() && options.target.kind == OutputKind::SharedLibrary);
    options.isSelfContained |= triple.isMusl() || triple.isWindowsGNUEnvironment() || (isMade && !hasSystemLibrary(triple));
    if (options.isSelfContained && !triple.isMacOSX()) {
        triple.setEnvironment(triple.isOSLinux() ? llvm::Triple::Musl : llvm::Triple::GNU);
        options.target.triple = triple.str();
    }
}

COptions cOptions(const Options& options) {
    return {.triple = tripleOf(options),
            .sysroot = options.sysroot,
            .includePaths = options.includePaths,
            .defines = options.defines,
            .isSelfContained = options.isSelfContained,
            .keepsComments = options.isForEditor};
}

bool readProgram(const Options& options, const FileReader& read, Analysis& analysis) {
    if (!loadModules(options.source, read, analysis.set, options.package, options.samples)) {
        return false;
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
    return true;
}

bool analyze(const Options& options, Analysis& analysis) {
    const FileReader read = [&](const std::string& path, std::string& text) {
        if (options.testsLibrary && path == options.source) {
            text = importWholeLibrary();
            return true;
        }
        return readSource(path, text);
    };
    if (!readProgram(options, read, analysis)) {
        return fail("cannot read '" + options.source + "'");
    }
    analysis.set.modules.front().isSample |= options.testsLibrary; // It uses nothing of what it imports.
    // Broken syntax would only lead to more errors about the same places.
    if (!analysis.set.hasSyntaxErrors()) {
        analysis.headers->read(analysis.set);
        check(analysis.set, *analysis.headers, analysis.program);
    }
    std::cerr << analysis.set.render();
    return !analysis.set.hasErrors();
}

} // namespace crucio
