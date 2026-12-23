#pragma once

#include <llvm/TargetParser/Triple.h>

#include <string>
#include <vector>

namespace crucio {

struct LinkOptions {
    std::vector<std::string> objects;
    std::vector<std::string> libraries; ///< Names, as in `-lm`.
    std::string output;
    std::string sysroot; ///< May be empty.
    std::string script; ///< Says where everything goes in memory. May be empty.
    bool keepsDebugInfo = false;
    bool usesCpp = false; ///< Whether the C++ library is needed.
    bool isShared = false; ///< Whether this makes a shared library.
};

/// Links an executable or a shared library inside this process. The C library of the target system
/// must be installed. Returns false and sets `problem` if that fails.
bool link(const LinkOptions& options, const llvm::Triple& triple, std::string& problem);

/// Puts object files into a static library. `members` has the name of each one
/// there. Returns false and sets `problem` if that fails.
bool makeArchive(const std::vector<std::pair<std::string, std::string>>& members, const std::string& output,
                 const llvm::Triple& triple, std::string& problem);

} // namespace crucio
