#pragma once

#include "semantic/Scopes.h"

namespace crucio {

/// Makes sure that a function uses up every resource exactly once, whichever
/// way it goes. The body must have been checked without errors. `isCopyable`
/// tells resources from other types.
std::vector<ScopeProblem> checkMoves(const Function& function,
                                     const std::function<bool(const Type*)>& isCopyable);

} // namespace crucio
