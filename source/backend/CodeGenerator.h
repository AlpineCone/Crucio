#pragma once

#include "semantic/Ir.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace crucio {

enum class BuildMode : uint8_t {
    Debug,       ///< Not optimized, all checks, debug information.
    ReleaseSafe, ///< Optimized, all checks.
    ReleaseFast, ///< Optimized, no checks.
};

struct DebugMap;

/// What is made of a program.
enum class OutputKind : uint8_t { Executable, StaticLibrary, SharedLibrary, Object };

struct TargetOptions {
    std::string triple; ///< Empty for this machine.
    BuildMode mode = BuildMode::Debug;
    OutputKind kind = OutputKind::Executable;
    bool hasDebugInfo = false; ///< Also in the release modes. Debug builds always have it.
    bool findsRaces = false; ///< Every access to memory is watched while the program runs.
    bool runsTests = false; ///< The program runs its tests instead of `main`.
    /// Is filled in if a debugger wants to control the program, which then has code for that.
    DebugMap* debugMap = nullptr;
};

/// Whether programs for this target run without an operating system.
inline bool hasNoSystem(const llvm::Triple& triple) { return triple.getOS() == llvm::Triple::UnknownOS; }

/// Returns null and sets `problem` if the target is unknown.
std::unique_ptr<llvm::TargetMachine> createTarget(const TargetOptions& options, std::string& problem);

/// What the names of the functions start with that Clang makes to call C.
inline constexpr const char* bridgePrefix = "crucioBridge_";

/// Makes the functions for C that the program needs, and those of `text`, which
/// is in C and may use the headers of the program. Returns null if there are
/// none, or after an error, and then sets the last argument.
using MakeBridges = std::function<std::unique_ptr<llvm::Module>(const std::string& text, bool usesHeaders, std::string& problem)>;

/// Turns a program without errors into LLVM code and optimizes it. Returns null
/// and sets `problem` if the result is not valid, which is a compiler bug.
std::unique_ptr<llvm::Module> generate(const Program& program, llvm::LLVMContext& context,
                                       const MakeBridges& makeBridges, llvm::TargetMachine& target,
                                       const TargetOptions& options, std::string& problem);

/// How much memory the values of types take, for tools that explain a program.
class TypeLayouts {
public:
    TypeLayouts(const Program& program, const TargetOptions& options);
    ~TypeLayouts();
    TypeLayouts(const TypeLayouts&) = delete;
    TypeLayouts& operator=(const TypeLayouts&) = delete;

    struct Layout {
        uint64_t size = 0;
        uint64_t alignment = 1;
    };
    /// Nothing for a type that no value has, or that has a mistake in it.
    std::optional<Layout> of(const Type* type);
    /// Where a field of a struct begins. Only for a type with a layout.
    uint64_t offsetOf(const Type* type, size_t field);
    /// Where the flag of an optional or of a result is, for one that has one.
    uint64_t flagOffset(const Type* type);
    /// Where the error of a result is.
    uint64_t errorOffset(const Type* type);
    /// Where data of a variant is in an enum.
    uint64_t payloadOffset(const Type* type, const Variant& variant, size_t item);

private:
    struct Parts;
    std::unique_ptr<Parts> parts;
};

/// Writes an object file. Returns false and sets `problem` if that fails.
bool writeObject(llvm::Module& module, llvm::TargetMachine& target, const std::string& path,
                 std::string& problem);

} // namespace crucio
