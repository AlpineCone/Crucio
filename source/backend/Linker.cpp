#include "backend/Linker.h"

#include "c/Clang.h"
#include "c/SystemLibrary.h"

#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Driver/Tool.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <lld/Common/Driver.h>
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdlib>
#include <memory>
#include <optional>

LLD_HAS_DRIVER(coff)
LLD_HAS_DRIVER(elf)
LLD_HAS_DRIVER(macho)
LLD_HAS_DRIVER(mingw)

namespace crucio {

namespace {

/// Links a program that runs without an operating system.
bool linkBare(const LinkOptions& options, llvm::raw_ostream& stream) {
    std::vector<const char*> command = {"ld.lld", "-static", "-nostdlib", "--gc-sections", "--fatal-warnings", "-o", options.output.c_str()};
    if (!options.script.empty()) {
        command.insert(command.end(), {"-T", options.script.c_str()});
    }
    if (!options.keepsDebugInfo) {
        command.push_back("-s");
    }
    for (const std::string& object : options.objects) {
        command.push_back(object.c_str());
    }
    static constexpr lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}};
    return lld::lldMain(command, stream, stream, drivers).retCode == 0;
}

bool run(const std::vector<std::string>& command, llvm::ArrayRef<lld::DriverDef> drivers, std::string& problem) {
    std::vector<const char*> pointers;
    for (const std::string& argument : command) {
        pointers.push_back(argument.c_str());
    }
    llvm::raw_string_ostream stream(problem);
    return lld::lldMain(pointers, stream, stream, drivers).retCode == 0;
}

/// Links a program for Linux with the C library that the compiler brings along.
bool linkLinux(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    std::string folder;
    if (!findSystemLibrary(triple, folder, problem)) {
        return false;
    }
    std::vector<std::string> command = {"ld.lld", "-static", "-pie", "--no-dynamic-linker", "-z", "text", "-z", "relro", "-z", "now",
                                        "--gc-sections", "--eh-frame-hdr", "-o", options.output};
    if (!options.script.empty()) {
        command.insert(command.end(), {"-T", options.script});
    }
    if (!options.keepsDebugInfo) {
        command.emplace_back("-s");
    }
    command.push_back(folder + "/start.o");
    command.insert(command.end(), options.objects.begin(), options.objects.end());
    for (const std::string& name : options.libraries) {
        // These are parts of the library itself.
        if (!llvm::is_contained({"m", "c", "pthread", "dl", "rt", "util", "resolv", "crypt"}, name)) {
            command.push_back("-l" + name);
        }
    }
    command.push_back(folder + "/libc.a");
    static constexpr lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}};
    return run(command, drivers, problem);
}

/// Links a program or a library for Linux that uses the glibc of the system where it runs.
bool linkGlibc(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    std::string folder;
    if (!findSystemLibrary(triple, folder, problem)) {
        return false;
    }
    std::vector<std::string> command = {"ld.lld", "-z", "relro", "-z", "now", "-z", "noexecstack", "--gc-sections", "--eh-frame-hdr", "--as-needed",
                                        "--hash-style=gnu", "-o", options.output};
    if (options.isShared) {
        // The library uses its own functions even if a program has the same names.
        command.insert(command.end(), {"-shared", "-soname", llvm::sys::path::filename(options.output).str(), "--no-undefined", "-Bsymbolic",
                                       folder + "/startLibrary.o"});
    } else {
        command.insert(command.end(), {"-pie", "--dynamic-linker", (triple.isAArch64() ? "/lib/" : "/lib64/") + glibcName("ld", triple), folder + "/start.o"});
    }
    if (!options.script.empty()) {
        command.insert(command.end(), {"-T", options.script});
    }
    if (!options.keepsDebugInfo) {
        command.emplace_back("-s");
    }
    command.insert(command.end(), options.objects.begin(), options.objects.end());
    for (const std::string& name : options.libraries) {
        if (!isPartOfGlibc(name)) {
            command.push_back("-l" + name);
        }
    }
    command.push_back(folder + "/libc.a");
    for (const char* name : {"m", "pthread", "dl", "rt", "util", "resolv", "c", "ld"}) {
        command.push_back(folder + "/lib" + name + ".so");
    }
    static constexpr lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}};
    return run(command, drivers, problem);
}

/// Links a library for Android, which is also what an app is. The phone calls its functions.
bool linkAndroid(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    std::string folder;
    if (!findSystemLibrary(triple, folder, problem)) {
        return false;
    }
    // Newer phones have larger pages of memory.
    std::vector<std::string> command = {"ld.lld", "-shared", "-soname", llvm::sys::path::filename(options.output).str(), "--no-undefined", "-Bsymbolic",
                                        "-z", "max-page-size=16384", "-z", "relro", "-z", "now", "-z", "noexecstack", "--gc-sections", "--eh-frame-hdr",
                                        "--as-needed", "--hash-style=gnu", "-o", options.output, folder + "/startLibrary.o"};
    if (!options.keepsDebugInfo) {
        command.emplace_back("-s");
    }
    command.insert(command.end(), options.objects.begin(), options.objects.end());
    for (const std::string& name : options.libraries) {
        const std::string own = folder + "/lib" + name + ".so";
        command.push_back(llvm::sys::fs::exists(own) ? own : "-l" + name);
    }
    command.insert(command.end(), {folder + "/libc.a", folder + "/liblog.so", folder + "/libdl.so", folder + "/libc.so"});
    static constexpr lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}};
    return run(command, drivers, problem);
}

/// The same for Windows. The C library is a part of Windows itself since version 10.
bool linkWindows(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    std::string folder;
    if (!findSystemLibrary(triple, folder, problem)) {
        return false;
    }
    std::vector<std::string> command = {"ld.lld", "-m", triple.isAArch64() ? "arm64pe" : "i386pep", "-Bstatic", "--gc-sections", "-o", options.output};
    if (!options.keepsDebugInfo) {
        command.emplace_back("-s");
    }
    if (!options.hasConsole) {
        command.insert(command.end(), {"--subsystem", "windows", "-e", "mainCRTStartup"});
    }
    if (options.isShared) {
        const llvm::StringRef name(options.output);
        command.insert(command.end(), {"-shared", "-e", "DllMainCRTStartup", "--out-implib",
                                       (name.ends_with_insensitive(".dll") ? name.drop_back(4) : name).str() + ".lib"});
    }
    command.push_back(folder + (options.isShared ? "/startLibrary.o" : "/start.o"));
    command.insert(command.end(), options.objects.begin(), options.objects.end());
    std::vector<std::string> libraries = options.libraries;
    libraries.insert(libraries.end(), {"kernel32", "user32", "advapi32", "shell32", "ntdll"});
    for (const char* part : {"conio", "convert", "environment", "filesystem", "heap", "locale", "math", "multibyte", "private", "process",
                             "runtime", "stdio", "string", "time", "utility"}) {
        libraries.push_back("api-ms-win-crt-" + std::string(part) + "-l1-1-0");
    }
    for (const std::string& name : libraries) {
        std::vector<std::string> paths;
        if (!findWindowsLibrary(triple, folder, name, paths, problem)) {
            return false;
        }
        if (paths.empty()) {
            paths.push_back("-l" + name);
        }
        command.insert(command.end(), paths.begin(), paths.end());
    }
    command.push_back(folder + "/libc.a");
    static constexpr lld::DriverDef drivers[] = {{lld::MinGW, &lld::mingw::link}};
    return run(command, drivers, problem);
}

/// The same for macOS, where every program uses the library of the system.
bool linkMacos(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    if (!options.frameworks.empty()) {
        problem = "frameworks such as '" + options.frameworks[0] + "' need the SDK of Apple, which comes with Xcode";
        return false;
    }
    std::string folder;
    if (!findSystemLibrary(triple, folder, problem)) {
        return false;
    }
    const std::string version = triple.getOSVersion().getAsString();
    std::vector<std::string> command = {"ld64.lld", "-arch", triple.isAArch64() ? "arm64" : "x86_64", "-platform_version", "macos",
                                        version, version, "-o", options.output};
    if (options.isShared) {
        command.insert(command.end(), {"-dylib", "-install_name", "@rpath/" + llvm::sys::path::filename(options.output).str()});
    }
    command.insert(command.end(), options.objects.begin(), options.objects.end());
    for (const std::string& name : options.libraries) {
        if (!llvm::is_contained({"m", "c", "pthread", "dl", "util", "System"}, name)) {
            command.push_back("-l" + name);
        }
    }
    command.push_back(folder + "/libSystem.tbd");
    static constexpr lld::DriverDef drivers[] = {{lld::Darwin, &lld::macho::link}};
    return run(command, drivers, problem);
}

} // namespace

bool linkNames(const std::string& object, const std::string& script, const std::string& name, const std::string& output, std::string& problem) {
    static constexpr lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}};
    return run({"ld.lld", "-shared", "--version-script", script, "-soname", name, "-o", output, object}, drivers, problem);
}

bool hasSystemLibrary(const llvm::Triple& triple) {
    if (triple.isMacOSX()) {
        return !findMacSdk().empty();
    }
    clang::IgnoringDiagConsumer ignore;
    clang::DiagnosticOptions options;
    clang::DiagnosticsEngine diagnostics(llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(), options, &ignore, false);
    clang::driver::Driver driver("clang", triple.str(), diagnostics);
    driver.setCheckInputsExist(false); // It would not work out a command otherwise.
    // The names stay as they are here if there are no such files.
    const std::unique_ptr<clang::driver::Compilation> compilation(driver.BuildCompilation({"clang", "-pie", "program.o"}));
    int found = 0;
    if (triple.isWindowsMSVCEnvironment()) {
        for (const clang::driver::Command& job : compilation->getJobs()) {
            for (llvm::StringRef argument : job.getArguments()) {
                if (argument.consume_front("-libpath:")) {
                    found += llvm::sys::fs::exists(argument + "/libcmt.lib") ? 1 : 0;
                }
            }
        }
        return found != 0;
    }
    for (const clang::driver::Command& job : compilation->getJobs()) {
        for (const llvm::StringRef argument : job.getArguments()) {
            const llvm::StringRef name = llvm::sys::path::filename(argument);
            found += (name == "Scrt1.o" || name == "crtbeginS.o") && llvm::sys::fs::exists(argument) ? 1 : 0;
        }
    }
    return found == 2;
}

bool link(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    if (options.isSelfContained) {
        return triple.isMusl()      ? linkLinux(options, triple, problem)
               : triple.isAndroid() ? linkAndroid(options, triple, problem)
               : triple.isOSLinux() ? linkGlibc(options, triple, problem)
               : triple.isMacOSX() ? linkMacos(options, triple, problem)
                                   : linkWindows(options, triple, problem);
    }
    llvm::raw_string_ostream stream(problem);
    if (triple.getOS() == llvm::Triple::UnknownOS) {
        return linkBare(options, stream);
    }
    // Clang knows where each system keeps its C library and start-up code, so it
    // works out the command. It checks that the linker exists, and this program
    // is the linker.
    static int anchor = 0;
    const std::string self = llvm::sys::fs::getMainExecutable("crucio", &anchor);

    std::vector<std::string> arguments = {"clang", "-fuse-ld=lld", "-o", options.output};
    if (triple.isWindowsMSVCEnvironment()) {
        arguments.push_back("-llegacy_stdio_definitions"); // See clangCommand().
        // The same parts of Windows as in linkWindows().
        arguments.insert(arguments.end(), {"-lkernel32", "-luser32", "-ladvapi32", "-lshell32"});
    } else {
        arguments.push_back("--ld-path=" + self);
    }
    if (options.usesCpp) {
        arguments.push_back("--driver-mode=g++");
    }
    if (!options.sysroot.empty()) {
        arguments.push_back("--sysroot=" + options.sysroot);
    } else if (triple.isOSDarwin()) {
        if (const std::string sdk = findMacSdk(); !sdk.empty()) {
            arguments.insert(arguments.end(), {"-isysroot", sdk});
        }
    }
    if (options.keepsDebugInfo) {
        arguments.push_back("-g");
    } else if (!triple.isOSDarwin() && !triple.isWindowsMSVCEnvironment()) {
        arguments.push_back("-s");
    }
    const std::string name = llvm::sys::path::filename(options.output).str();
    if (options.isShared && triple.isOSDarwin()) {
        arguments.insert(arguments.end(), {"-dynamiclib", "-install_name", "@rpath/" + name});
    } else if (options.isShared && triple.isOSWindows()) {
        arguments.push_back("-shared");
    } else if (options.isShared) {
        // The library uses its own functions even if a program has the same names.
        arguments.insert(arguments.end(), {"-Wl,-soname," + name, "-Wl,--no-undefined", "-Wl,-Bsymbolic"});
    }
    if (!triple.isOSDarwin() && !triple.isOSWindows()) {
        arguments.push_back(options.isShared ? "-shared" : "-pie");
        arguments.push_back("-Wl,--gc-sections");
        arguments.push_back("-Wl,-z,relro,-z,now");
    }
    if (!options.script.empty()) {
        arguments.insert(arguments.end(), {"-Xlinker", "-T", "-Xlinker", options.script});
    }
    if (options.findsRaces) {
        arguments.push_back("-ltsan"); // Comes with GCC. It has to be the first library.
    }
    arguments.insert(arguments.end(), options.objects.begin(), options.objects.end());
    for (const std::string& library : options.libraries) {
        arguments.push_back("-l" + library);
    }
    if (triple.isOSDarwin()) {
        for (const std::string& framework : options.frameworks) {
            arguments.insert(arguments.end(), {"-framework", framework});
        }
    }
    if (triple.isWindowsMSVCEnvironment() && !options.hasConsole) {
        arguments.insert(arguments.end(), {"-Xlinker", "-subsystem:windows", "-Xlinker", "-entry:mainCRTStartup"});
    }
    std::vector<const char*> pointers;
    for (const std::string& argument : arguments) {
        pointers.push_back(argument.c_str());
    }

    clang::DiagnosticOptions diagnosticOptions;
    clang::TextDiagnosticPrinter printer(stream, diagnosticOptions);
    clang::DiagnosticsEngine diagnostics(llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(), diagnosticOptions,
                                         &printer, false);
    clang::driver::Driver driver(self, triple.str(), diagnostics);
    const std::unique_ptr<clang::driver::Compilation> compilation(driver.BuildCompilation(pointers));
    if (compilation == nullptr || compilation->containsError() || diagnostics.hasErrorOccurred()) {
        return false;
    }

    static constexpr lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link},
                                                 {lld::Darwin, &lld::macho::link},
                                                 {lld::WinLink, &lld::coff::link},
                                                 {lld::MinGW, &lld::mingw::link}};
    const char* const flavor = triple.isOSDarwin()               ? "ld64.lld"
                               : triple.isWindowsMSVCEnvironment() ? "lld-link"
                                                                   : "ld.lld";
    for (const clang::driver::Command& job : compilation->getJobs()) {
        if (!job.getCreator().isLinkJob()) {
            stream << "cannot run '" << job.getExecutable() << "' while linking\n";
            return false;
        }
        std::vector<const char*> command = {flavor};
        command.insert(command.end(), job.getArguments().begin(), job.getArguments().end());
        const lld::Result result = lld::lldMain(command, stream, stream, drivers);
        if (result.retCode != 0) {
            return false;
        }
    }
    return true;
}

bool makeArchive(const std::vector<std::pair<std::string, std::string>>& members, const std::string& output,
                 const llvm::Triple& triple, std::string& problem) {
    std::vector<llvm::NewArchiveMember> all;
    for (const auto& [name, path] : members) {
        llvm::Expected<llvm::NewArchiveMember> member = llvm::NewArchiveMember::getFile(path, true);
        if (!member) {
            problem = llvm::toString(member.takeError());
            return false;
        }
        member->MemberName = name;
        all.push_back(std::move(*member));
    }
    const auto kind = triple.isOSDarwin()    ? llvm::object::Archive::K_DARWIN
                      : triple.isOSWindows() ? llvm::object::Archive::K_COFF
                                             : llvm::object::Archive::K_GNU;
    if (llvm::Error failure = llvm::writeArchive(output, all, llvm::SymtabWritingMode::NormalSymtab, kind, true, false)) {
        problem = llvm::toString(std::move(failure));
        return false;
    }
    return true;
}

} // namespace crucio
