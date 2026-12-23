#pragma once

#include "syntax/Parser.h"

namespace crucio {

// What tools ask about declarations without knowing which kind they are.

/// The name that something declares. Empty for what has none.
Name nameOf(const Node* node);

/// Null for what cannot have any.
const Modifiers* modifiersOf(const Node* node);

/// The fields, variants and methods of a type.
List<Node*> membersOf(const Node* node);

/// The token after the part of a declaration that says how to use it: before
/// the body of a function, the braces of a type, or the semicolon at the end.
uint32_t endOfHead(const SyntaxTree& tree, const Node* node);

/// The declaration, also one inside of another, whose name begins at `offset`. Null if there is none.
const Node* findDeclaration(const SyntaxTree& tree, uint32_t offset);

} // namespace crucio
