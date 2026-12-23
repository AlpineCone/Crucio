#pragma once

#include "syntax/Lexer.h"

#include <string_view>
#include <vector>

namespace crucio {

/// A keyword, or a piece of code with places to fill in.
struct Keyword {
    std::string_view name;
    std::string_view code; ///< Empty for the name alone.
    std::string_view about;
};

/// What may be written at a place, judged by the tokens in front of it. That also
/// works where the rest of the code makes no sense yet.
struct KeywordsHere {
    std::vector<Keyword> keywords;
    /// A statement or declaration starts here, or the return type after `pub`.
    bool startsLine = false;
    bool wantsTypes = false;
    /// Most likely a keyword is meant, not a name.
    bool prefersKeywords = false;
    /// A new name is written here, so nothing that exists already fits.
    bool isNewName = false;
    /// The value of a variant can be written here, or the pattern of a case.
    bool isPattern = false;
};

KeywordsHere keywordsAt(std::string_view text, const TokenList& tokens, uint32_t place);

} // namespace crucio
