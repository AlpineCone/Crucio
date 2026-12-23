#pragma once

#include <string>
#include <vector>

namespace crucio {

/// Runs `crucio doc` with these arguments. Returns the exit code.
int writeDocumentation(const std::vector<std::string>& arguments);

} // namespace crucio
