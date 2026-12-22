#pragma once

#include "semantic/Ir.h"

#include <string>

namespace crucio {

/// Writes a C header for the functions that a library exports, and for the types
/// that they use. `path` is where it will be, and headers next to it are found
/// from there. Nothing if there are no such functions.
std::string makeExportHeader(const Program& program, const std::string& path);

} // namespace crucio
