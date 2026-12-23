#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace crucio {

/// Text with the characters replaced that mean something in HTML.
std::string escapeHtml(std::string_view text);

/// How the parts of a text that are code become HTML.
struct CodeWriter {
    std::function<std::string(std::string_view)> name;                         ///< Between backticks.
    std::function<std::string(std::string_view, std::string_view)> block; ///< A block and the word after its backticks.
};

/// Turns Markdown into HTML: paragraphs, headings, lists, quotes, tables, code,
/// links, bold and italic text. HTML in it is shown as it is written.
std::string markdownToHtml(std::string_view text, const CodeWriter& code);

/// The first sentence of a text in Markdown.
std::string firstSentence(std::string_view text);

} // namespace crucio
