#pragma once

#include <string>

namespace crucio {

/// Reads a source file. Returns false after reporting a problem with it.
bool readSource(const std::string& path, std::string& text);

} // namespace crucio
