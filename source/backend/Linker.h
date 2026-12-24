#pragma once

#include <llvm/TargetParser/Triple.h>

#include <string>
#include <vector>

namespace crucio {

struct LinkOptions {
    std::vector<std::string> objects;
    std::vector<std::string> libraries; ///< Names, as in `-lm`.
    std::vector<std::string> frameworks; ///< Those of macOS, such as `Cocoa`.
    std::string output;
    std::string sysroot; ///< May be empty.
    std::string script; ///< Says where everything goes in memory. May be empty.
    bool keepsDebugInfo = false;
    bool usesCpp = false; ///< Whether the C++ library is needed.
    bool hasConsole = true; ///< Whether Windows opens a console for the program.
    bool isShared = false; ///< Whether this makes a shared library.
    bool findsRaces = false; ///< Whether the program needs the library that watches its memory.
    bool isSelfContained = false; ///< Whether nothing comes from the system.
};

/// Whether the C library for a system is installed, and what programs for it need
/// besides. Only for Linux.
bool hasSystemLibrary(const llvm::Triple& triple);

/// Links an executable or a shared library inside this process. Returns false and sets `problem` if that fails.
bool link(const LinkOptions& options, const llvm::Triple& triple, std::string& problem);

/// Makes a shared library for Linux that only says which names the real one has. `name`
/// is what programs look for, and `script` has the versions of the names.
bool linkNames(const std::string& object, const std::string& script, const std::string& name, const std::string& output, std::string& problem);

/// Puts object files into a static library. `members` has the name of each one
/// there. Returns false and sets `problem` if that fails.
bool makeArchive(const std::vector<std::pair<std::string, std::string>>& members, const std::string& output,
                 const llvm::Triple& triple, std::string& problem);

} // namespace crucio
