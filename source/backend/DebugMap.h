#pragma once

#include "semantic/Ir.h"
#include "text/SourceFile.h"

#include <cstdint>
#include <string>
#include <vector>

namespace crucio {

/// What a debugger knows about the code of a program. Building with one of
/// these adds a call to the runtime of the debugger in front of every
/// statement of the program itself. The standard library stays as it is.
struct DebugMap {
    static constexpr uint32_t none = UINT32_MAX;

    struct Function {
        std::string name;
        const SourceFile* file = nullptr;
        const Module* module = nullptr;
    };
    struct Variable {
        std::string name;
        const Type* type = nullptr;
        uint32_t slot = 0;        ///< Which address in the frame of its function leads to it.
        uint32_t previous = none; ///< The variable declared before it that can be seen as well.
    };
    /// A place where the program can stop.
    struct Site {
        LineColumn place;
        uint32_t function = 0;
        uint32_t lastVariable = none; ///< The latest one that can be seen here.
        bool canStop = true;          ///< False for the start of a function, before its variables exist.
    };

    std::vector<Function> functions;
    std::vector<Variable> variables;
    std::vector<Site> sites;
    std::vector<const Global*> globals; ///< In the order of their addresses in the program.
};

} // namespace crucio
