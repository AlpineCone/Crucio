#pragma once

#include <llvm/ADT/StringRef.h>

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
/// For programs that use the glibc of the system where they run, it also has files such
/// as `libm.so`, which say what is in the libraries there.
/// For Android, it has them for all libraries of the phone.
/// For macOS, it only has `libSystem.tbd`, which says what is in the library there.
bool findSystemLibrary(const llvm::Triple& triple, std::string& folder, std::string& problem);

/// Whether programs for this target use the glibc of the system where they run.
bool usesGlibc(const llvm::Triple& triple);

/// The file of a part of glibc that a program looks for when it starts, such as
/// `libm.so.6` for `m`. The dynamic linker itself is `ld`.
std::string glibcName(llvm::StringRef library, const llvm::Triple& triple);

/// Whether the compiler knows what is in this library for programs that use glibc.
bool isPartOfGlibc(llvm::StringRef library);

/// Finds what belongs to a library of Windows in this folder, or makes it: an
/// import library for a DLL, a static library, or both. Adds nothing to `paths` if
/// the compiler does not know the name.
bool findWindowsLibrary(const llvm::Triple& triple, const std::string& folder, const std::string& name,
                        std::vector<std::string>& paths, std::string& problem);

} // namespace crucio
