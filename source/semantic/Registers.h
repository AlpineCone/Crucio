#pragma once

#include "semantic/Types.h"

#include <string>
#include <string_view>

namespace crucio {

/// A register that inline assembly names.
struct Register {
    std::string name;      ///< For LLVM, and as wide as the value.
    std::string family;    ///< The same for all names of one register: `rax` for `al`.
    std::string problem{}; ///< Why it cannot be used. Empty if it can.
};

/// Whether some register can hold a value of this type.
bool fitsRegister(const Type* type);

/// Finds the register for a value. `isArm` tells the two kinds of processors
/// apart, which have different names.
Register findRegister(std::string_view name, const Type* type, bool isArm);

/// Finds a register that the code only changes.
Register findChanged(std::string_view name, bool isArm);

} // namespace crucio
