#include "backend/Linker.h"

#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Driver/Tool.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <lld/Common/Driver.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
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

/// Where Xcode keeps the macOS SDK, or nothing.
std::string findMacSdk() {
    if (const char* chosen = std::getenv("SDKROOT")) {
        return chosen;
    }
    llvm::SmallString<128> path;
    if (llvm::sys::fs::createTemporaryFile("crucio-sdk", "txt", path)) {
        return {};
    }
    const std::optional<llvm::StringRef> redirects[] = {"", llvm::StringRef(path), ""};
    std::string sdk;
    if (llvm::sys::ExecuteAndWait("/usr/bin/xcrun", {"xcrun", "--sdk", "macosx", "--show-sdk-path"}, std::nullopt,
                                  redirects) == 0) {
        if (auto text = llvm::MemoryBuffer::getFile(path)) {
            sdk = (*text)->getBuffer().trim().str();
        }
    }
    llvm::sys::fs::remove(path);
    return sdk;
}

} // namespace

bool link(const LinkOptions& options, const llvm::Triple& triple, std::string& problem) {
    llvm::raw_string_ostream stream(problem);
    // Clang knows where each system keeps its C library and start-up code, so it
    // works out the command. It checks that the linker exists, and this program
    // is the linker.
    static int anchor = 0;
    const std::string self = llvm::sys::fs::getMainExecutable("crucio", &anchor);

    std::vector<std::string> arguments = {"clang", "-fuse-ld=lld", "--ld-path=" + self, "-o", options.output};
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
    if (!triple.isOSDarwin() && !triple.isOSWindows()) {
        arguments.push_back("-pie");
        arguments.push_back("-Wl,--gc-sections");
        arguments.push_back("-Wl,-z,relro,-z,now");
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

} // namespace crucio
