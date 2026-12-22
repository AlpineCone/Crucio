#pragma once

#include "c/Headers.h"
#include "semantic/Ir.h"
#include "semantic/Module.h"

namespace crucio {

/// Checks parsed files and fills in their program. The program may be used only
/// if no error was reported. It refers to the files, so they must outlive it.
void check(ModuleSet& set, Headers& headers, Program& program);

} // namespace crucio
