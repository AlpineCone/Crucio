#pragma once

#include "backend/CodeGenerator.h"
#include "c/Clang.h"

#include <set>
#include <string>
#include <vector>

namespace crucio {

/// Compiles C, C++, Objective-C and assembly files on all processors. The results
/// stay in the user's folder for such files, and are used again until a file that
/// went into them changes. `objects` gets one path for each source, and nobody may
/// change or remove those files. `messages` gets errors, and
/// also warnings if a source is not in `quiet`.
bool compileSources(const std::vector<std::string>& sources, const std::set<std::string>& quiet, const COptions& options,
                    const TargetOptions& target, std::vector<std::string>& objects, std::string& messages);

} // namespace crucio
