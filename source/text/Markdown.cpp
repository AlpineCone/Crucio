#include "text/Markdown.h"

#include <algorithm>
#include <cctype>
#include <vector>

namespace crucio {

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isWord(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || static_cast<unsigned char>(c) >= 0x80; }

std::string_view trimmed(std::string_view text) {
    const size_t begin = std::min(text.find_first_not_of(" \t\r"), text.size());
    text.remove_prefix(begin);
    return text.substr(0, text.find_last_not_of(" \t\r") + 1);
}

/// Only these are links. Others, such as `javascript:`, could do anything.
bool isSafeLink(std::string_view target) {
    const size_t colon = target.find(':');
    return colon == std::string_view::npos || target.find('/') < colon || target.starts_with("https:") || target.starts_with("http:") ||
           target.starts_with("mailto:");
}

class Writer {
public:
    explicit Writer(const CodeWriter& code) : code(code) {}

    std::string blocks(const std::vector<std::string_view>& lines) {
        std::string out;
        for (size_t i = 0; i < lines.size();) {
            i = block(lines, i, out);
        }
        return out;
    }

    std::string inlines(std::string_view text) {
        std::string out;
        for (size_t i = 0; i < text.size();) {
            const char c = text[i];
            if (c == '\\' && i + 1 < text.size() && std::ispunct(static_cast<unsigned char>(text[i + 1])) != 0) {
                out += escapeHtml(text.substr(i + 1, 1));
                i += 2;
            } else if (c == '`') {
                const size_t count = std::min(text.find_first_not_of('`', i), text.size()) - i;
                const size_t end = text.find(std::string(count, '`'), i + count);
                if (end == std::string_view::npos) {
                    out += text.substr(i, count);
                    i += count;
                    continue;
                }
                out += code.name(count == 1 ? text.substr(i + 1, end - i - 1) : trimmed(text.substr(i + count, end - i - count)));
                i = end + count;
            } else if ((c == '*' || c == '_') && emphasis(text, i, out)) {
            } else if (c == '[' && link(text, i, out)) {
            } else if (c == 'h' && (i == 0 || !isWord(text[i - 1])) && (text.substr(i).starts_with("https://") || text.substr(i).starts_with("http://"))) {
                size_t end = std::min(text.find_first_of(" <>\"`\t", i), text.size());
                while (std::string_view(".,;:!?)").contains(text[end - 1])) {
                    --end;
                }
                const std::string target = escapeHtml(text.substr(i, end - i));
                out += "<a href=\"" + target + "\">" + target + "</a>";
                i = end;
            } else {
                out += escapeHtml(text.substr(i, 1));
                ++i;
            }
        }
        return out;
    }

private:
    const CodeWriter& code;

    bool emphasis(std::string_view text, size_t& i, std::string& out) {
        const size_t count = text.substr(i).starts_with(std::string(2, text[i])) ? 2 : 1;
        const std::string mark(count, text[i]);
        const size_t begin = i + count;
        // `a_b` and `2 * 3` are not meant.
        if (begin >= text.size() || text[begin] == ' ' || (text[i] == '_' && i > 0 && isWord(text[i - 1]))) {
            return false;
        }
        for (size_t end = text.find(mark, begin + 1); end != std::string_view::npos; end = text.find(mark, end + 1)) {
            const bool isLonger = count == 1 && end + 1 < text.size() && text[end + 1] == text[i];
            if (isLonger) {
                ++end;
            } else if (text[end - 1] != ' ' && (text[i] != '_' || end + count >= text.size() || !isWord(text[end + count]))) {
                const char* const tag = count == 2 ? "strong" : "em";
                out += "<" + std::string(tag) + ">" + inlines(text.substr(begin, end - begin)) + "</" + tag + ">";
                i = end + count;
                return true;
            }
        }
        return false;
    }

    bool link(std::string_view text, size_t& i, std::string& out) {
        int depth = 0;
        size_t end = i;
        for (; end < text.size(); ++end) {
            depth += text[end] == '[' ? 1 : text[end] == ']' ? -1 : 0;
            if (depth == 0) {
                break;
            }
        }
        if (end + 1 >= text.size() || text[end + 1] != '(') {
            return false;
        }
        const size_t close = text.find(')', end);
        if (close == std::string_view::npos) {
            return false;
        }
        const std::string_view target = trimmed(text.substr(end + 2, close - end - 2));
        const std::string label = inlines(text.substr(i + 1, end - i - 1));
        out += isSafeLink(target) ? "<a href=\"" + escapeHtml(target) + "\">" + label + "</a>" : label;
        i = close + 1;
        return true;
    }

    /// How long the mark of a list item is with its space, or 0.
    static size_t itemMark(std::string_view line, bool& isNumbered) {
        const size_t begin = std::min(line.find_first_not_of(' '), line.size());
        size_t end = begin;
        while (end < line.size() && isDigit(line[end])) {
            ++end;
        }
        isNumbered = end > begin;
        const bool isMark = end < line.size() && (isNumbered ? line[end] == '.' : line[end] == '-' || line[end] == '*' || line[end] == '+');
        return isMark && end + 1 < line.size() && line[end + 1] == ' ' ? end + 2 : 0;
    }

    static size_t indentOf(std::string_view line) { return std::min(line.find_first_not_of(' '), line.size()); }

    static bool isRow(std::string_view line) { return trimmed(line).starts_with('|'); }

    static size_t headingLevel(std::string_view line) {
        const size_t count = std::min(line.find_first_not_of('#'), line.size());
        return count >= 1 && count <= 6 && count < line.size() && line[count] == ' ' ? count : 0;
    }

    std::vector<std::string> cells(std::string_view line) {
        std::vector<std::string> result;
        line = trimmed(line);
        line.remove_prefix(1);
        std::string cell;
        for (size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '|') {
                cell += '|';
                ++i;
            } else if (line[i] == '|') {
                result.push_back(inlines(trimmed(cell)));
                cell.clear();
            } else {
                cell += line[i];
            }
        }
        if (!trimmed(cell).empty()) {
            result.push_back(inlines(trimmed(cell)));
        }
        return result;
    }

    /// Writes the block that begins at this line. Returns the line after it.
    size_t block(const std::vector<std::string_view>& lines, size_t i, std::string& out) {
        const std::string_view line = lines[i];
        const std::string_view text = trimmed(line);
        if (text.empty()) {
            return i + 1;
        }
        if (text.starts_with("```")) {
            std::string inside;
            size_t end = i + 1;
            for (; end < lines.size() && !trimmed(lines[end]).starts_with("```"); ++end) {
                const std::string_view each = lines[end];
                inside += each.substr(std::min(indentOf(each), indentOf(line)));
                inside += '\n';
            }
            out += code.block(inside, trimmed(text.substr(3)));
            return end + 1;
        }
        if (const size_t level = headingLevel(text); level != 0) {
            // The page has larger headings of its own.
            const std::string tag = "h" + std::to_string(std::min<size_t>(level + 3, 6));
            out += "<" + tag + ">" + inlines(trimmed(text.substr(level))) + "</" + tag + ">\n";
            return i + 1;
        }
        if (text.starts_with(">")) {
            std::vector<std::string_view> inside;
            for (; i < lines.size() && trimmed(lines[i]).starts_with(">"); ++i) {
                std::string_view each = trimmed(lines[i]).substr(1);
                inside.push_back(each.starts_with(' ') ? each.substr(1) : each);
            }
            out += "<blockquote>" + blocks(inside) + "</blockquote>\n";
            return i;
        }
        if (isRow(line) && i + 1 < lines.size() && isRow(lines[i + 1]) && lines[i + 1].find_first_not_of("|-: \t\r") == std::string_view::npos) {
            const auto row = [&](std::string_view each, const char* tag) {
                out += "<tr>";
                for (const std::string& cell : cells(each)) {
                    out += "<" + std::string(tag) + ">" + cell + "</" + tag + ">";
                }
                out += "</tr>\n";
            };
            out += "<div class=\"table\"><table>\n";
            row(line, "th");
            for (i += 2; i < lines.size() && isRow(lines[i]); ++i) {
                row(lines[i], "td");
            }
            out += "</table></div>\n";
            return i;
        }
        bool isNumbered = false;
        if (itemMark(line, isNumbered) != 0) {
            return list(lines, i, isNumbered, out);
        }
        std::string paragraph(text);
        for (++i; i < lines.size(); ++i) {
            const std::string_view next = trimmed(lines[i]);
            bool ignored = false;
            if (next.empty() || next.starts_with("```") || next.starts_with(">") || headingLevel(next) != 0 || itemMark(lines[i], ignored) != 0) {
                break;
            }
            paragraph += "\n" + std::string(next);
        }
        out += "<p>" + inlines(paragraph) + "</p>\n";
        return i;
    }

    size_t list(const std::vector<std::string_view>& lines, size_t i, bool isNumbered, std::string& out) {
        const size_t indent = indentOf(lines[i]);
        const std::string tag = isNumbered ? "ol" : "ul";
        out += "<" + tag + ">\n";
        while (i < lines.size() && indentOf(lines[i]) == indent) {
            bool isSame = false;
            const size_t mark = itemMark(lines[i], isSame);
            if (mark == 0 || isSame != isNumbered) {
                break;
            }
            // What belongs to an item is indented like its text, and empty lines may be in between.
            std::vector<std::string_view> inside = {lines[i].substr(mark)};
            bool hasSpace = false;
            for (++i; i < lines.size(); ++i) {
                if (trimmed(lines[i]).empty()) {
                    size_t next = i;
                    while (next < lines.size() && trimmed(lines[next]).empty()) {
                        ++next;
                    }
                    if (next == lines.size() || indentOf(lines[next]) <= indent) {
                        i = next < lines.size() && indentOf(lines[next]) == indent ? next : i;
                        break;
                    }
                    hasSpace = true;
                    inside.emplace_back();
                } else if (indentOf(lines[i]) > indent) {
                    inside.push_back(lines[i].substr(std::min(indentOf(lines[i]), mark)));
                } else {
                    break;
                }
            }
            std::string item = blocks(inside);
            if (!hasSpace && item.starts_with("<p>")) {
                const size_t end = item.find("</p>");
                item = item.substr(3, end - 3) + item.substr(end + 4);
            }
            item = item.substr(0, item.find_last_not_of('\n') + 1);
            out += "<li>" + item + "</li>\n";
        }
        out += "</" + tag + ">\n";
        return i;
    }
};

} // namespace

std::string escapeHtml(std::string_view text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

std::string markdownToHtml(std::string_view text, const CodeWriter& code) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        lines.push_back(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return Writer(code).blocks(lines);
}

std::string firstSentence(std::string_view text) {
    text = text.substr(0, text.find("\n\n"));
    for (size_t i = 0; i + 1 < text.size(); ++i) {
        // Not after `e.g.` and similar, where a small letter follows.
        if ((text[i] == '.' || text[i] == '!' || text[i] == '?') && (text[i + 1] == ' ' || text[i + 1] == '\n') &&
            (i + 2 >= text.size() || std::islower(static_cast<unsigned char>(text[i + 2])) == 0)) {
            text = text.substr(0, i + 1);
            break;
        }
    }
    std::string result(trimmed(text));
    std::ranges::replace(result, '\n', ' ');
    return result;
}

} // namespace crucio
