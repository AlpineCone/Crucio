#pragma once

#include <string>
#include <vector>

namespace llvm {
class Triple;
}

namespace crucio {

/// Whether the compiler brings along what programs for this target are linked
/// with, so that they need nothing from the system where they are built.
bool hasOwnLibrary(const llvm::Triple& triple);

/// Finds the folder with the files that a program is linked with instead of those
/// of the system. They are musl for Linux and mingw-w64 for Windows, and the
/// compiler compiles them the first time they are needed. Returns false after a
/// problem. The folder has:
/// - `start.o`, which comes first, or `startLibrary.o` for a DLL
/// - `libc.a`, with everything else
/// For macOS, it only has `libSystem.tbd`, which says what is in the library there.
bool findSystemLibrary(const llvm::Triple& triple, std::string& folder, std::string& problem);

/// Finds what belongs to a library of Windows in this folder, or makes it: an
/// import library for a DLL, a static library, or both. Adds nothing to `paths` if
/// the compiler does not know the name.
bool findWindowsLibrary(const llvm::Triple& triple, const std::string& folder, const std::string& name,
                        std::vector<std::string>& paths, std::string& problem);

} // namespace crucio
