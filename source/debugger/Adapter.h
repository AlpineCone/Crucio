#pragma once

namespace crucio {

/// `crucio debug-adapter`: lets an editor control a program, with the Debug
/// Adapter Protocol over standard input and output. Returns the exit code.
int serveDebugger();

} // namespace crucio
