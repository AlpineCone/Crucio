#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crucio {

// Texts that an editor shows about a declaration.

/// "4 bytes at 8", for a field.
std::string bytesAt(uint64_t size, uint64_t offset);

/// Indented lines of code with a comment after each. The comments of short lines
/// begin below each other.
std::string linesWithComments(const std::vector<std::pair<std::string, std::string>>& lines);

/// Turns a comment from a C header into Markdown. Most of them use the commands of
/// Doxygen, as `\param`. `isName` tells which words are names that the headers declare.
std::string markdownFromC(const std::string& comment, const std::function<bool(std::string_view)>& isName);

} // namespace crucio
