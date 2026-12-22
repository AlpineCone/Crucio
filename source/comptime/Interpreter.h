#pragma once

#include "semantic/Ir.h"

#include <functional>
#include <string>

namespace crucio {

/// What running a part of a program while compiling came to.
struct Evaluation {
    enum class Status : uint8_t {
        Done,
        Unknown, ///< It depends on a parameter of generic code.
        Failed,  ///< See `problem`.
        Broken,  ///< It uses code with an error that was reported already.
    };
    Status status = Status::Done;
    Expr* value = nullptr; ///< A constant, if a value was asked for.
    std::string problem;
    std::string trace; ///< Where it happened, if that is inside a function.
};

/// Makes sure that a function is checked. Returns false if it cannot run,
/// because it has errors or is being checked at the moment.
using PrepareFunction = std::function<bool(Function&)>;

/// An address near the end of the stack that is in use.
uintptr_t stackAddress();

/// Computes a checked expression that stands outside of every function. The
/// result behaves exactly as it would in the program, except that everything
/// that would stop the program is a failure.
Evaluation evaluate(Program& program, const Expr& expr, const PrepareFunction& prepare);

/// Runs a checked block.
Evaluation execute(Program& program, const Function& block, const PrepareFunction& prepare);

} // namespace crucio
