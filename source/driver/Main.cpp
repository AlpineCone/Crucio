#include "syntax/Parser.h"
#include "text/Diagnostics.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace crucio;

constexpr std::string_view usage =
    "usage: crucio <command> [options] <files>\n"
    "\n"
    "  check <files>    report syntax errors\n"
    "  tree <files>     print the syntax tree, for debugging the compiler\n"
    "  help             show this text\n"
    "\n"
    "options for check and tree:\n"
    "  --statements     treat each file as the inside of a function\n";

std::optional<std::string> readFile(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return std::nullopt;
    }
    std::string text(std::istreambuf_iterator<char>(stream), {});
    if (stream.bad()) {
        return std::nullopt;
    }
    return text;
}

int run(const std::vector<std::string>& arguments) {
    const std::string command = arguments.empty() ? "help" : arguments[0];
    if (command == "help" || command == "--help") {
        std::cout << usage;
        return 0;
    }
    if (command != "check" && command != "tree") {
        std::cerr << "crucio: unknown command '" << command << "'\n\n" << usage;
        return 2;
    }

    ParseMode mode = ParseMode::File;
    std::vector<std::string> paths;
    for (size_t i = 1; i < arguments.size(); ++i) {
        if (arguments[i] == "--statements") {
            mode = ParseMode::Statements;
        } else if (arguments[i].starts_with("-")) {
            std::cerr << "crucio: unknown option '" << arguments[i] << "'\n";
            return 2;
        } else {
            paths.push_back(arguments[i]);
        }
    }
    if (paths.empty()) {
        std::cerr << "crucio: no files given\n";
        return 2;
    }

    bool failed = false;
    for (const std::string& path : paths) {
        std::optional<std::string> text = readFile(path);
        if (!text) {
            std::cerr << "crucio: cannot read '" << path << "'\n";
            failed = true;
            continue;
        }
        if (text->size() > SourceFile::maxSize) {
            std::cerr << "crucio: '" << path << "' is too large\n";
            failed = true;
            continue;
        }
        const SourceFile file(path, std::move(*text));
        Diagnostics diagnostics;
        SyntaxTree tree;
        parse(file, diagnostics, tree, mode);
        std::cerr << diagnostics.render(file);
        failed |= diagnostics.hasErrors();
        if (command == "tree") {
            std::cout << dump(tree);
        }
    }
    return failed ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    return run({argv + 1, argv + argc});
}
