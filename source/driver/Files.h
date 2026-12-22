#pragma once

#include <string>

namespace crucio {

/// Reads a source file. Returns false if that fails or the file is too large.
bool readSource(const std::string& path, std::string& text);

} // namespace crucio
