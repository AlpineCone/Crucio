#pragma once

#include <llvm/Support/JSON.h>

#include <string>

namespace crucio {

/// Reads the text of the next message from the standard input. The Language
/// Server Protocol and the Debug Adapter Protocol have the same messages.
/// Returns false at the end of the input.
bool readMessage(std::string& content);

void sendMessage(llvm::json::Object message);

} // namespace crucio
