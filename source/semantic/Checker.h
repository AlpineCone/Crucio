#pragma once

#include "c/Headers.h"
#include "semantic/Index.h"
#include "semantic/Ir.h"
#include "semantic/Module.h"

namespace crucio {

/// Checks parsed files and fills in their program. The program may be used only
/// if no error was reported. It refers to the files, so they must outlive it.
/// With an index, also notes what each name means, for editors.
void check(ModuleSet& set, Headers& headers, Program& program, Index* index = nullptr);

} // namespace crucio
