#pragma once

namespace crucio {

/// Runs `crucio language-server`: answers an editor over the standard input and
/// output with the Language Server Protocol, until it says goodbye. Returns the exit code.
int serveEditor();

} // namespace crucio
