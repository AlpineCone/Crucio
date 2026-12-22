#pragma once

#include "syntax/Arena.h"
#include "syntax/Ast.h"
#include "syntax/Lexer.h"

namespace crucio {

/// A parsed file: its tokens and its tree.
struct SyntaxTree {
    const SourceFile* file = nullptr;
    TokenList source;
    Arena arena;
    List<Node*> items;
};

enum class ParseMode {
    File,       ///< Declarations, as in a source file.
    Statements, ///< The inside of a function. Used by tests and by tools.
};

/// Parses a whole file. Always produces a tree: code that cannot be understood
/// is reported, becomes an ErrorNode, and parsing goes on after it.
void parse(const SourceFile& file, Diagnostics& diagnostics, SyntaxTree& tree,
           ParseMode mode = ParseMode::File);

/// Parses the expression that `lexInText` has added to the tokens of the tree,
/// from the token `first` on.
Node* parseInText(const SourceFile& file, Diagnostics& diagnostics, SyntaxTree& tree, uint32_t first);

/// The tree as indented text, for tests and for debugging.
std::string dump(const SyntaxTree& tree);

} // namespace crucio
