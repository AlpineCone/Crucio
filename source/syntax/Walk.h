#pragma once

#include "syntax/Ast.h"

#include <functional>

namespace crucio {

/// Calls `visit` for every node right below `node`, in the order of the text.
/// Missing children are left out, so `visit` never gets null.
void forEachChild(const Node* node, const std::function<void(const Node*)>& visit);

} // namespace crucio
