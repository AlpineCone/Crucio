#include "backend/Linker.h"

#include "c/Clang.h"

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

} // namespace

bool link(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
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
        arguments.push_back("-lkernel32");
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
    arguments.insert(arguments.end(), options.objects.begin(), options.objects.end());
    for (const std::string& library : options.libraries) {
        arguments.push_back("-l" + library);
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
