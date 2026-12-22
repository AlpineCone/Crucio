#pragma once

#include <string>
#include <vector>

namespace crucio {

/// `crucio build` and `crucio run`. Returns the exit code of the compiler, or
/// of the program that ran.
int build(const std::vector<std::string>& arguments, bool runs);

/// `crucio check` for one program. Returns whether it has no errors.
bool checkProgram(const std::string& path);

} // namespace crucio
