#include "syntax/Comments.h"

#include <algorithm>
#include <regex>
#include <string_view>

namespace crucio {

namespace {

/// Comments on lines that follow each other, from `first` on and before `end`.
struct Run {
    size_t first = 0;
    size_t end = 0;
};

bool isLine(const SyntaxTree& tree, size_t comment, std::string_view start) {
    return tree.file->text(tree.source.comments[comment]).starts_with(start);
}

/// Whether nothing but spaces is before a comment on its line.
bool isAlone(const SyntaxTree& tree, size_t comment) {
    const uint32_t begin = tree.source.comments[comment].begin;
    const LineColumn place = tree.file->lineColumn(begin);
    const std::string_view before = tree.file->text({begin - (place.column - 1), begin});
    return before.find_first_not_of(" \t") == std::string_view::npos;
}

uint32_t lineOf(const SyntaxTree& tree, size_t comment) { return tree.file->lineColumn(tree.source.comments[comment].begin).line; }

/// All comments from `first` on whose lines follow each other and begin in this way.
Run runFrom(const SyntaxTree& tree, size_t first, std::string_view start) {
    Run run{first, first + 1};
    while (run.end < tree.source.comments.size() && isLine(tree, run.end, start) && lineOf(tree, run.end) == lineOf(tree, run.end - 1) + 1) {
        ++run.end;
    }
    return run;
}

Documentation read(const SyntaxTree& tree, Run run) {
    Documentation result;
    const LineColumn place = tree.file->lineColumn(tree.source.comments[run.first].begin);
    result.line = place.line;
    result.column = place.column - 1;
    for (size_t i = run.first; i < run.end; ++i) {
        std::string_view line = tree.file->text(tree.source.comments[i]);
        line.remove_prefix(line.starts_with("///") ? 3 : 2);
        if (line.starts_with(" ")) {
            line.remove_prefix(1);
        }
        while (line.ends_with('\r') || line.ends_with(' ')) {
            line.remove_suffix(1);
        }
        result.text += line;
        result.text += '\n';
    }
    return result;
}

void addSamples(const Documentation& from, const std::string& module, std::vector<Sample>& samples) {
    std::vector<std::string> lines;
    for (size_t at = 0; at < from.text.size();) {
        const size_t end = from.text.find('\n', at);
        lines.push_back(from.text.substr(at, end - at));
        at = end + 1;
    }
    const auto isFence = [&](size_t i) { return lines[i].starts_with("```"); };
    // Text after `/// ` keeps its column.
    const std::string margin(from.column + 4, ' ');
    const std::string name = module.substr(module.rfind('.') + 1);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!isFence(i)) {
            continue;
        }
        const size_t begin = i + 1;
        size_t end = begin;
        while (end < lines.size() && !isFence(end)) {
            ++end;
        }
        i = end;
        if (lines[begin - 1] != "```crucio") {
            continue;
        }
        std::string code;
        size_t imports = begin; // The line after the last import at the start.
        bool isStart = true;
        for (size_t j = begin; j < end; ++j) {
            const size_t text = lines[j].find_first_not_of(' ');
            isStart = isStart && (text == std::string::npos || lines[j].compare(text, 7, "import ") == 0);
            imports = isStart && text != std::string::npos ? j + 1 : imports;
            code += lines[j] + '\n';
        }
        // Everyone would write this import, so the sample does not have to.
        const bool usesModule = std::regex_search(code, std::regex("\\b" + name + "\\.")) && !code.contains("import " + module + ";");
        const auto make = [&](std::string_view before, std::string_view after) {
            Sample sample;
            sample.line = from.line + static_cast<uint32_t>(begin) - 1;
            sample.text = std::string(sample.line - 1, '\n') + (usesModule ? "import " + module + ";" : "");
            for (size_t j = begin; j < end; ++j) {
                sample.text += (j == imports ? std::string(before) : "") + '\n' + (lines[j].empty() ? "" : margin + lines[j]);
            }
            sample.text += (imports == end ? std::string(before) : "") + '\n' + std::string(after) + '\n';
            return sample;
        };
        Sample sample = make("", "");
        const SourceFile file("", sample.text);
        Diagnostics diagnostics;
        SyntaxTree tree;
        parse(file, diagnostics, tree);
        samples.push_back(diagnostics.hasErrors() ? make(" test \"the sample in line " + std::to_string(sample.line) + "\" {", "}") : sample);
    }
}

} // namespace

Documentation documentationBefore(const SyntaxTree& tree, uint32_t token) {
    const auto& tokens = tree.source.tokens;
    const auto& comments = tree.source.comments;
    const auto next = std::ranges::lower_bound(comments, tokens[token].range.begin, {}, &SourceRange::begin);
    size_t first = static_cast<size_t>(next - comments.begin());
    const size_t end = first;
    const uint32_t before = token == 0 ? 0 : tokens[token - 1].range.end;
    uint32_t line = tree.file->lineColumn(tokens[token].range.begin).line;
    while (first > 0 && comments[first - 1].begin >= before && isLine(tree, first - 1, "///") && lineOf(tree, first - 1) + 1 == line &&
           isAlone(tree, first - 1)) {
        --first;
        --line;
    }
    return first == end ? Documentation() : read(tree, {first, end});
}

Documentation documentationOfFile(const SyntaxTree& tree) {
    const Token& token = tree.source.tokens.front();
    if (tree.source.comments.empty() || tree.source.comments.front().begin > token.range.begin || !isLine(tree, 0, "//")) {
        return {};
    }
    const Run run = runFrom(tree, 0, "//");
    const bool isSeparate = tree.file->lineColumn(token.range.begin).line > lineOf(tree, run.end - 1) + 1 || token.kind == TokenKind::Import ||
                            run.end < tree.source.comments.size() || token.kind == TokenKind::EndOfFile;
    return isSeparate ? read(tree, run) : Documentation();
}

std::vector<Sample> findSamples(const SyntaxTree& tree, const std::string& module) {
    std::vector<Sample> samples;
    if (!tree.file->text().contains("```crucio")) {
        return samples;
    }
    const Documentation top = documentationOfFile(tree);
    addSamples(top, module, samples);
    for (size_t i = 0; i < tree.source.comments.size(); ++i) {
        if (!isLine(tree, i, "///") || !isAlone(tree, i)) {
            continue;
        }
        const Run run = runFrom(tree, i, "///");
        i = run.end - 1;
        if (const Documentation each = read(tree, run); top.text.empty() || each.line != top.line) {
            addSamples(each, module, samples);
        }
    }
    return samples;
}

} // namespace crucio
