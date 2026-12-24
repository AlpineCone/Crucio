#pragma once

#include <llvm/ADT/IntrusiveRefCntPtr.h>
#include <llvm/Support/VirtualFileSystem.h>

#include <memory>
#include <string>
#include <vector>

namespace clang {
class CompilerInvocation;
class DiagnosticConsumer;
} // namespace clang

namespace crucio {

/// What C code is compiled for, and where its headers are.
struct COptions {
    std::string triple;
    std::string sysroot; ///< May be empty.
    std::vector<std::string> includePaths;
    std::vector<std::string> defines; ///< `NAME` or `NAME=value`.
    /// Whether the C library is the one that the compiler brings along. For Linux, that is
    /// musl or what programs need for glibc, as `triple` says.
    bool isSelfContained = false;
    bool isLibraryItself = false; ///< Whether this is about files of that library.
    bool keepsComments = false;   ///< Whether an editor wants to show those of the headers.
};

/// A folder that exists only inside this process. It has Clang's own headers
/// and, for programs that need nothing from the system, those of the C library.
extern const char* const virtualFolder;

/// The real files, together with `files` in the virtual folder.
llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>
createFileSystem(const COptions& options, const std::vector<std::pair<std::string, std::string>>& files = {});

/// The start of a command for the Clang driver.
std::vector<std::string> clangCommand(const COptions& options);

/// Works out how Clang compiles the file at the end of `command`. Returns null
/// after an error, which `diagnostics` gets.
std::shared_ptr<clang::CompilerInvocation>
createInvocation(const std::vector<std::string>& command,
                 llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> files, clang::DiagnosticConsumer& diagnostics);

/// Where Xcode keeps the macOS SDK, or nothing.
std::string findMacSdk();

} // namespace crucio
