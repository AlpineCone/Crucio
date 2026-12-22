#pragma once

#include "semantic/Ir.h"

#include <functional>
#include <string>
#include <vector>

namespace crucio {

struct ScopeProblem {
    SourceRange range;
    std::string message;
    std::string hint;
};

/// Finds pointers that would outlive what they point to, in a function whose
/// body was checked without errors. `prepare` is called before the fields of a
/// type are looked at.
std::vector<ScopeProblem> checkScopes(const Function& function,
                                      const std::function<void(const Type*)>& prepare);

} // namespace crucio
