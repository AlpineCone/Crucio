#pragma once

#include "syntax/Parser.h"

#include <string>

namespace crucio {

/// The text of a file in the style of Crucio. Only spaces and line breaks change:
/// where a line may end is up to the writer, while indentation, spaces inside of
/// lines and the places of braces are not. A file keeps one of two ways to place
/// opening braces, the one that it uses more often. The file must have no errors.
std::string format(const SyntaxTree& tree);

} // namespace crucio
