#pragma once

#include "semantic/Ir.h"
#include "syntax/Parser.h"

namespace crucio {

/// Checks a parsed file and fills in its program. The program may be used only
/// if no error was reported.
void check(const SyntaxTree& tree, Diagnostics& diagnostics, Program& program);

} // namespace crucio
