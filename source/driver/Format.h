#pragma once

#include <string>
#include <vector>

namespace crucio {

/// Runs `crucio format` with these arguments. Returns the exit code.
int formatFiles(const std::vector<std::string>& arguments);

} // namespace crucio
