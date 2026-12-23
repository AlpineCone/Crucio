#pragma once

#include <string>

namespace llvm {
class Triple;
}

namespace crucio {

/// The files that a program for Linux is linked with instead of those of the
/// system. The compiler brings musl along for that, and compiles it the first
/// time it is needed.
struct LinuxLibrary {
    std::string start;   ///< An object file that comes first.
    std::string library; ///< A static library with everything else.
};

/// Finds these files, or makes them. Returns false after a problem.
bool findLinuxLibrary(const llvm::Triple& triple, LinuxLibrary& library, std::string& problem);

} // namespace crucio
