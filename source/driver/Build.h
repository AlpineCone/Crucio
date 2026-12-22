#pragma once

#include <string>
#include <vector>

namespace crucio {

/// `crucio build` and `crucio run`. Returns the exit code of the compiler, or
/// of the program that ran.
int build(const std::vector<std::string>& arguments, bool runs);

} // namespace crucio
