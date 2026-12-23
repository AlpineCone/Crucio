#pragma once

#include "semantic/Ir.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>

#include <memory>
#include <string>

namespace crucio {

enum class BuildMode : uint8_t {
    Debug,       ///< Not optimized, all checks, debug information.
    ReleaseSafe, ///< Optimized, all checks.
    ReleaseFast, ///< Optimized, no checks.
};

/// What is made of a program.
enum class OutputKind : uint8_t { Executable, StaticLibrary, SharedLibrary, Object };

struct TargetOptions {
    std::string triple; ///< Empty for this machine.
    BuildMode mode = BuildMode::Debug;
    OutputKind kind = OutputKind::Executable;
    bool runsTests = false; ///< The program runs its tests instead of `main`.
};

/// Returns null and sets `problem` if the target is unknown.
std::unique_ptr<llvm::TargetMachine> createTarget(const TargetOptions& options, std::string& problem);

/// What the names of the functions start with that Clang makes to call C.
inline constexpr const char* bridgePrefix = "crucioBridge_";

/// Turns a program without errors into LLVM code and optimizes it. `bridges` has
/// functions that it calls, and may be null. Returns null
/// and sets `problem` if the result is not valid, which is a compiler bug.
std::unique_ptr<llvm::Module> generate(const Program& program, llvm::LLVMContext& context,
                                       std::unique_ptr<llvm::Module> bridges, llvm::TargetMachine& target,
                                       const TargetOptions& options, std::string& problem);

/// Writes an object file. Returns false and sets `problem` if that fails.
bool writeObject(llvm::Module& module, llvm::TargetMachine& target, const std::string& path,
                 std::string& problem);

} // namespace crucio
