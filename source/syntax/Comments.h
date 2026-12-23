#pragma once

#include "syntax/Parser.h"

#include <cstdint>
#include <string>
#include <vector>

namespace crucio {

/// What comments say about something, in Markdown and without their slashes.
struct Documentation {
    std::string text;
    uint32_t line = 0;   ///< Of its first line in the file.
    uint32_t column = 0; ///< Where the comments begin, counted from 0.
};

/// The `///` comments right before the declaration that begins with this token.
Documentation documentationBefore(const SyntaxTree& tree, uint32_t token);

/// The comments at the start of a file, if there is an import or an empty line
/// after them.
Documentation documentationOfFile(const SyntaxTree& tree);

/// A piece of code in the documentation, as a file of its own. Its lines have the
/// same numbers as in the file that it comes from.
struct Sample {
    std::string text;
    uint32_t line = 0; ///< Of the three backticks before it.
};

/// The code in all blocks of a file that begin with "```crucio". Statements become a
/// test. `module` is the name of the file for imports, which samples do not have to
/// write.
std::vector<Sample> findSamples(const SyntaxTree& tree, const std::string& module);

} // namespace crucio
