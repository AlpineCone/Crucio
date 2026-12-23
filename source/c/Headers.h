#pragma once

#include "c/Clang.h"
#include "semantic/Ir.h"
#include "semantic/Module.h"

#include <llvm/IR/Module.h>

#include <memory>
#include <optional>
#include <string>

namespace crucio {

/// What a name in a C header stands for. A name can be a type and something
/// else at the same time, such as `stat`.
struct CSymbol {
    const Type* type = nullptr;
    Function* function = nullptr;
    Global* global = nullptr;
    Expr* value = nullptr; ///< A constant.
    std::string problem{}; ///< Why the name cannot be used, when all others are null.
};

/// The C headers of a program. Clang reads all of them as one file, so a type
/// that two headers mention is the same type. The program refers to names in
/// here, so this must outlive it.
class Headers {
public:
    Headers(const COptions& options, Program& program);
    ~Headers();
    Headers(const Headers&) = delete;
    Headers& operator=(const Headers&) = delete;

    /// Reads all headers. Reports the ones that are missing or broken where
    /// they are imported.
    void read(ModuleSet& set);

    /// Finds a name in a header or in one that it includes. Creates what it
    /// stands for in the program. Nothing if there is no such name.
    std::optional<CSymbol> find(const Module& header, std::string_view name);

    /// What an editor shows for a name in a header.
    struct Description {
        std::string declaration; ///< In C, without a body.
        std::string comment;     ///< Without its slashes and stars.
        std::string path;        ///< Of the file that it is in.
        LineColumn place;
        bool isType = false;
        std::optional<uint64_t> size{}; ///< Of a value of a type, in bytes. Nothing if C hides it.
        uint64_t alignment = 1;
        uint64_t unused = 0;     ///< How many of its bytes lie between the fields or after them.
    };
    std::optional<Description> describe(const Module& header, std::string_view name);

    /// All names that a header or one that it includes declares.
    std::vector<std::string> list(const Module& header);

    /// C functions which this compiler cannot call directly are called through
    /// functions that Clang makes, together with those in `text`. Returns null if
    /// there are none, or if that fails, and then sets `problem`.
    std::unique_ptr<llvm::Module> makeBridges(llvm::LLVMContext& context, bool isOptimized,
                                              const std::string& text, bool usesHeaders, std::string& problem);

private:
    class Reader;
    std::unique_ptr<Reader> reader;
};

} // namespace crucio
