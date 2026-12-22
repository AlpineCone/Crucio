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
    bool keepsDebugInfo = false;
    bool usesCpp = false; ///< Whether the C++ library is needed.
};

/// Links an executable inside this process. The C library of the target system
/// must be installed. Returns false and sets `problem` if that fails.
bool link(const LinkOptions& options, const llvm::Triple& triple, std::string& problem);

} // namespace crucio
