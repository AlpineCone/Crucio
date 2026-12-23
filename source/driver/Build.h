#pragma once

#include <memory>
#include <string>
#include <vector>

namespace crucio {

struct DebugMap;
struct Program;
struct TargetOptions;

/// `crucio build` and `crucio run`. Returns the exit code of the compiler, or
/// of the program that ran.
int build(const std::vector<std::string>& arguments, bool runs);

/// A program that was built for the debugger, and what the compiler knows about it.
class DebuggedProgram {
public:
    DebuggedProgram();
    ~DebuggedProgram();
    DebuggedProgram(const DebuggedProgram&) = delete;
    DebuggedProgram& operator=(const DebuggedProgram&) = delete;

    /// Takes the arguments of `crucio run`. Returns false after printing what is wrong.
    bool build(const std::vector<std::string>& arguments);

    const std::string& path() const;
    const std::vector<std::string>& arguments() const; ///< The ones for the program.
    const Program& program() const;
    const DebugMap& map() const;
    const TargetOptions& target() const;

private:
    struct Parts;
    std::unique_ptr<Parts> parts;
};

/// `crucio test`. Returns 0 if all tests are good.
int test(const std::vector<std::string>& arguments);

/// `crucio check` for one program. Returns whether it has no errors.
bool checkProgram(const std::string& path);

/// The same for all outputs of the project around the current folder.
bool checkProject();

/// `crucio create`: a new folder with a project. Returns the exit code.
int createProject(const std::vector<std::string>& arguments);

} // namespace crucio
