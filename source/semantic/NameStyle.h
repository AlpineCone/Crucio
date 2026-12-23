#pragma once

#include "semantic/Module.h"

namespace crucio {

/// Warns about names that do not look like those of other Crucio code:
/// PascalCase for types and the values of enums, camelCase for all others.
void checkNameStyle(Module& module);

} // namespace crucio
