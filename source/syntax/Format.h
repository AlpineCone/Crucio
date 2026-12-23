#pragma once

#include "syntax/Parser.h"

#include <cstdint>
#include <string>

namespace crucio {

/// Where the opening brace of code goes that takes more than one line.
enum class BraceStyle : uint8_t {
    OwnLine,
    SameLine, ///< Behind what it belongs to.
};

/// The text of a file in the style of Crucio. Only spaces and line breaks change:
/// where a line may end is up to the writer, while indentation, spaces inside of
/// lines and the places of braces are not. The file must have no errors.
std::string format(const SyntaxTree& tree, BraceStyle style = BraceStyle::OwnLine);

} // namespace crucio
