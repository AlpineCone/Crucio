#include "driver/Format.h"

#include "driver/Files.h"
#include "syntax/Format.h"
#include "text/Diagnostics.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>

namespace crucio {

namespace {

namespace fs = std::filesystem;

/// Whether two files have the same tokens and comments, apart from the space around them.
bool isSame(const TokenList& a, const SourceFile& fileA, const TokenList& b, const SourceFile& fileB) {
    const auto areSame = [&](SourceRange x, SourceRange y) { return fileA.text(x) == fileB.text(y); };
    const auto endOf = [](const TokenList& list) { return std::ranges::find(list.tokens, TokenKind::EndOfFile, &Token::kind); };
    return std::equal(a.tokens.begin(), endOf(a), b.tokens.begin(), endOf(b),
                      [&](const Token& x, const Token& y) { return x.kind == y.kind && areSame(x.range, y.range); }) &&
           a.comments.size() == b.comments.size();
}

/// The text of a file in the style of Crucio, or nothing if it has errors.
std::optional<std::string> formatText(const std::string& path, const std::string& text, BraceStyle style) {
    const SourceFile file(path, text);
    Diagnostics diagnostics;
    SyntaxTree tree;
    parse(file, diagnostics, tree);
    if (diagnostics.hasErrors()) {
        std::cerr << diagnostics.render(file);
        return std::nullopt;
    }
    std::string made = format(tree, style);
    // Nobody should lose code to a mistake in here.
    const SourceFile result(path, made);
    Diagnostics others;
    if (!isSame(tree.source, file, lex(result, others), result) || others.hasErrors()) {
        std::cerr << "crucio: '" << path << "' stays as it is, because formatting it would change it. This is a mistake in the compiler\n";
        return std::nullopt;
    }
    return made;
}

/// Adds the Crucio files in a folder, without those that builds made or that are hidden.
void addFiles(const fs::path& folder, std::vector<std::string>& paths) {
    std::vector<fs::path> entries;
    std::error_code ignored;
    for (const fs::directory_entry& entry : fs::directory_iterator(folder, ignored)) {
        entries.push_back(entry.path());
    }
    std::ranges::sort(entries);
    for (const fs::path& entry : entries) {
        const std::string name = entry.filename().string();
        if (fs::is_directory(entry, ignored)) {
            const bool isMade = name == "build" && fs::exists(folder / "project.cru", ignored);
            if (!isMade && !name.starts_with(".") && !fs::is_symlink(entry, ignored)) {
                addFiles(entry, paths);
            }
        } else if (entry.extension() == ".cru") {
            paths.push_back(entry.generic_string());
        }
    }
}

} // namespace

int formatFiles(const std::vector<std::string>& arguments) {
    bool isCheck = false;
    // All options count, also those that come later.
    const BraceStyle style = std::ranges::contains(arguments, "--same-line-braces") ? BraceStyle::SameLine : BraceStyle::OwnLine;
    std::vector<std::string> paths;
    for (const std::string& argument : arguments) {
        if (argument == "--check") {
            isCheck = true;
        } else if (argument == "--same-line-braces") {
            continue;
        } else if (argument == "-") {
            const std::string text{std::istreambuf_iterator<char>(std::cin), {}};
            const std::optional<std::string> made = formatText("-", text, style);
            std::cout << made.value_or("");
            return made ? 0 : 1;
        } else if (argument.starts_with("-")) {
            std::cerr << "crucio: unknown option '" << argument << "'\n";
            return 2;
        } else if (std::error_code ignored; fs::is_directory(argument, ignored)) {
            addFiles(argument, paths);
        } else {
            paths.push_back(argument);
        }
    }
    if (paths.empty() && std::ranges::all_of(arguments, [](const std::string& argument) { return argument.starts_with("--"); })) {
        addFiles(".", paths);
    }
    if (paths.empty()) {
        std::cerr << "crucio: there are no Crucio files here\n";
        return 2;
    }
    bool isGood = true;
    for (const std::string& path : paths) {
        std::string text;
        if (!readSource(path, text)) {
            std::cerr << "crucio: cannot read '" << path << "'\n";
            isGood = false;
            continue;
        }
        const std::optional<std::string> made = formatText(path, text, style);
        isGood &= made.has_value();
        if (!made || *made == text) {
            continue;
        }
        std::cout << path << '\n';
        if (isCheck) {
            isGood = false;
        } else if (std::ofstream file(path, std::ios::binary); !(file << *made).flush()) {
            std::cerr << "crucio: cannot write '" << path << "'\n";
            isGood = false;
        }
    }
    return isGood ? 0 : 1;
}

} // namespace crucio
