#include "server/Messages.h"

#include <llvm/Support/raw_ostream.h>

#include <cstdio>
#include <iostream>

namespace crucio {

namespace json = llvm::json;

namespace {

constexpr size_t largestMessage = size_t{256} << 20;

} // namespace

bool readMessage(std::string& content) {
    size_t length = 0;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.ends_with('\r')) {
            line.pop_back();
        }
        if (line.empty()) {
            if (length == 0) {
                continue;
            }
            content.resize(length);
            return static_cast<bool>(std::cin.read(content.data(), static_cast<std::streamsize>(length)));
        }
        const auto [name, value] = llvm::StringRef(line).split(':');
        if (name.equals_insensitive("Content-Length") && (value.trim().getAsInteger(10, length) || length > largestMessage)) {
            return false;
        }
    }
    return false;
}

void sendMessage(json::Object message) {
    std::string text;
    llvm::raw_string_ostream(text) << json::Value(std::move(message));
    const std::string head = "Content-Length: " + std::to_string(text.size()) + "\r\n\r\n";
    std::fwrite(head.data(), 1, head.size(), stdout);
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
}

} // namespace crucio
