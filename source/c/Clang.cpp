#include "c/Clang.h"

#include "Library.h"
#include "c/Archives.h"

#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/Driver/CreateInvocationFromArgs.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <llvm/TargetParser/Triple.h>

#include <cstdlib>
#include <optional>

namespace crucio {

#ifdef _WIN32
const char* const virtualFolder = "C:/__crucio__";
#else
const char* const virtualFolder = "/__crucio__";
#endif

llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>
createFileSystem(const COptions& options, const std::vector<std::pair<std::string, std::string>>& files) {
    const std::string folder = virtualFolder;
    auto memory = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
    for (const auto& [name, text] : clangHeaders()) {
        memory->addFile(folder + "/include/" + name, 0, llvm::MemoryBuffer::getMemBuffer(text, name, false));
    }
    if (options.isSelfContained && llvm::Triple(options.triple).isOSLinux()) {
        for (const auto& [name, text] : linuxFiles()) {
            if (options.isLibraryItself || name.starts_with("musl/bits/") || name.starts_with("musl/include/")) {
                memory->addFile(folder + "/linux/" + name, 0, llvm::MemoryBuffer::getMemBuffer(text, name, false));
            }
        }
    }
    if (options.isLibraryItself) {
        memory->addFile(folder + "/linux/runtime.c", 0, llvm::MemoryBuffer::getMemBuffer(linuxRuntime));
    }
    for (const auto& [name, text] : files) {
        memory->addFile(folder + "/" + name, 0, llvm::MemoryBuffer::getMemBufferCopy(text, name));
    }
    auto result = llvm::makeIntrusiveRefCnt<llvm::vfs::OverlayFileSystem>(llvm::vfs::getRealFileSystem());
    result->pushOverlay(std::move(memory));
    return result;
}

std::vector<std::string> clangCommand(const COptions& options) {
    static int anchor = 0;
    std::vector<std::string> command = {llvm::sys::fs::getMainExecutable("crucio", &anchor),
                                        "--target=" + options.triple,
                                        std::string("-resource-dir=") + virtualFolder};
    const llvm::Triple triple(options.triple);
    if (!options.sysroot.empty()) {
        command.push_back("--sysroot=" + options.sysroot);
    } else if (triple.isOSDarwin()) {
        if (const std::string sdk = findMacSdk(); !sdk.empty()) {
            command.insert(command.end(), {"-isysroot", sdk});
        }
    }
    if (triple.getOS() == llvm::Triple::UnknownOS) {
        // Without an operating system, there is no C library either.
        command.insert(command.end(), {"-ffreestanding", "-fno-pic", "-nostdlibinc"});
        if (triple.isX86()) {
            command.push_back("-mno-red-zone");
        }
    } else if (!triple.isOSWindows()) {
        command.push_back("-fPIC");
    }
    if (triple.isWindowsMSVCEnvironment()) {
        // Makes printf and its relatives ordinary functions. link() adds the
        // library that has them.
        command.push_back("-D_NO_CRT_STDIO_INLINE");
    }
    for (const std::string& path : options.includePaths) {
        command.push_back("-I" + path);
    }
    if (options.isSelfContained && triple.isOSLinux()) {
        const std::string folder = std::string(virtualFolder) + "/linux/musl/";
        command.insert(command.end(), {"-nostdlibinc", "-isystem", folder + "bits/" + (triple.isAArch64() ? "aarch64" : "x86_64"),
                                       "-isystem", folder + "include"});
    }
    for (const std::string& define : options.defines) {
        command.push_back("-D" + define);
    }
    return command;
}

std::shared_ptr<clang::CompilerInvocation>
createInvocation(const std::vector<std::string>& command,
                 llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> files, clang::DiagnosticConsumer& diagnostics) {
    std::vector<const char*> pointers;
    for (const std::string& argument : command) {
        pointers.push_back(argument.c_str());
    }
    clang::DiagnosticOptions diagnosticOptions;
    clang::CreateInvocationOptions options;
    options.Diags = llvm::makeIntrusiveRefCnt<clang::DiagnosticsEngine>(
        llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(), diagnosticOptions, &diagnostics, false);
    options.VFS = std::move(files);
    return clang::createInvocation(pointers, options);
}

std::string findMacSdk() {
    if (const char* chosen = std::getenv("SDKROOT")) {
        return chosen;
    }
    // Asking takes a while, and the answer stays the same.
    static const std::string found = [] {
        std::string sdk;
        llvm::SmallString<128> path;
        if (llvm::sys::fs::createTemporaryFile("crucio-sdk", "txt", path)) {
            return sdk;
        }
        const std::optional<llvm::StringRef> redirects[] = {"", llvm::StringRef(path), ""};
        if (llvm::sys::ExecuteAndWait("/usr/bin/xcrun", {"xcrun", "--sdk", "macosx", "--show-sdk-path"},
                                      std::nullopt, redirects) == 0) {
            if (auto text = llvm::MemoryBuffer::getFile(path)) {
                sdk = (*text)->getBuffer().trim().str();
            }
        }
        llvm::sys::fs::remove(path);
        return sdk;
    }();
    return found;
}

} // namespace crucio
