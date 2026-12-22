#pragma once

#include "syntax/Token.h"
#include "text/Diagnostics.h"

#include <vector>

namespace crucio {

struct TokenList {
    /// All tokens in order. The last one is always EndOfFile.
    std::vector<Token> tokens;
    /// Comments in order. White space is whatever lies between the two lists,
    /// so nothing in the file is lost.
    std::vector<SourceRange> comments;
};

/// Splits a file into tokens. Bad input is reported and becomes an Invalid
/// token or a literal token, so the parser always has something to work with.
TokenList lex(const SourceFile& file, Diagnostics& diagnostics);

/// Splits the expression in braces that begins at `begin` in a string literal,
/// whose text ends at `end`, and adds its tokens. They end with the ':' or '}'
/// after the expression and an EndOfFile. Returns where that ':' or '}' is, or
/// `end` if there is none.
uint32_t lexInText(const SourceFile& file, Diagnostics& diagnostics, uint32_t begin, uint32_t end,
                   std::vector<Token>& tokens);

} // namespace crucio
