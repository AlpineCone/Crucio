#pragma once

#include <string>
#include <vector>

namespace crucio {

/// `crucio build` and `crucio run`. Returns the exit code of the compiler, or
/// of the program that ran.
int build(const std::vector<std::string>& arguments, bool runs);

/// `crucio test`. Returns 0 if all tests are good.
int test(const std::vector<std::string>& arguments);

/// `crucio check` for one program. Returns whether it has no errors.
bool checkProgram(const std::string& path);

/// The same for all outputs of the project around the current folder.
bool checkProject();

/// `crucio create`: a new folder with a project. Returns the exit code.
int createProject(const std::vector<std::string>& arguments);

} // namespace crucio
