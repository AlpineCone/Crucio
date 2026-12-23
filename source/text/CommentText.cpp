#include "text/CommentText.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>

namespace crucio {

std::string bytesAt(uint64_t size, uint64_t offset) { return std::format("{} byte{} at {}", size, size == 1 ? "" : "s", offset); }

std::string linesWithComments(const std::vector<std::pair<std::string, std::string>>& lines) {
    constexpr size_t mostColumns = 40;
    size_t column = 0;
    const auto lastLine = [](const std::string& code) { return code.size() - (code.rfind('\n') + 1); };
    for (const auto& [code, comment] : lines) {
        if (const size_t length = lastLine(code); !comment.empty() && length <= mostColumns) {
            column = std::max(column, length);
        }
    }
    std::string result;
    for (const auto& [code, comment] : lines) {
        result += "    " + code;
        if (!comment.empty()) {
            const size_t length = lastLine(code);
            result += std::string(length < column ? column - length + 1 : 1, ' ') + "// " + comment;
        }
        result += "\n";
    }
    return result;
}

namespace {

bool isNameCharacter(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

std::string_view trimmed(std::string_view text) {
    const size_t begin = std::min(text.find_first_not_of(" \t\r"), text.size());
    return text.substr(begin, text.find_last_not_of(" \t\r") + 1 - begin);
}

/// Cuts the first word off a text.
std::string_view takeWord(std::string_view& text) {
    text = trimmed(text);
    const size_t end = std::min(text.find_first_of(" \t"), text.size());
    const std::string_view word = text.substr(0, end);
    text = trimmed(text.substr(end));
    return word;
}

class CommentReader {
public:
    explicit CommentReader(const std::function<bool(std::string_view)>& isName) : isName(isName) {}

    std::string read(std::string_view comment) {
        bool isCode = false;
        while (!comment.empty()) {
            const size_t end = std::min(comment.find('\n'), comment.size());
            const std::string_view whole = comment.substr(0, end);
            comment.remove_prefix(std::min(end + 1, comment.size()));
            std::string_view line = trimmed(whole);
            const bool isFence = line.starts_with("```");
            if (isFence || (isCode ? startsWithCommand(line, "endcode") : startsWithCommand(line, "code") || startsWithCommand(line, "verbatim")) ||
                (isCode && startsWithCommand(line, "endverbatim"))) {
                endBlock();
                isCode = !isCode;
                const bool isC = isFence ? line.size() > 3 : startsWithCommand(line, "code");
                out += isCode ? (isC ? "```c\n" : "```text\n") : "```\n\n";
                continue;
            }
            if (isCode) {
                out += std::string(whole) + "\n";
            } else {
                readLine(line);
            }
        }
        endBlock();
        out += isCode ? "```\n" : "";
        while (out.ends_with('\n')) {
            out.pop_back();
        }
        return std::move(out);
    }

private:
    const std::function<bool(std::string_view)>& isName;
    std::string out;
    std::string block; ///< The paragraph or item that is being read.
    std::string group; ///< The heading of the last list, so that it is there only once.
    bool isInCode = false; ///< Whether a backtick is open.

    static bool startsWithCommand(std::string_view line, std::string_view name) {
        return line.size() > name.size() && (line[0] == '\\' || line[0] == '@') && line.substr(1).starts_with(name) &&
               (line.size() == name.size() + 1 || !isNameCharacter(line[name.size() + 1]));
    }

    void endBlock() {
        if (!block.empty()) {
            out += block + (group.empty() ? "\n\n" : "\n");
            block.clear();
        }
        isInCode = false;
    }

    /// Ends the last list, too.
    void endGroup() {
        endBlock();
        if (!group.empty()) {
            out += "\n";
            group.clear();
        }
    }

    void add(std::string_view text) {
        const std::string more = inlineText(trimmed(text));
        if (!more.empty()) {
            block += (block.empty() || block.ends_with(' ') ? "" : " ") + more;
        }
    }

    void startItem(const std::string& heading) {
        endBlock();
        if (group != heading) {
            endGroup();
            out += "**" + heading + "**\n\n";
            group = heading;
        }
        block = "- ";
    }

    void readLine(std::string_view line) {
        if (line.empty()) {
            // The parameters often have an empty line between them.
            endBlock();
            return;
        }
        if (line[0] == '\\' || line[0] == '@') {
            size_t end = 1;
            while (end < line.size() && isNameCharacter(line[end])) {
                ++end;
            }
            const std::string command(line.substr(1, end - 1));
            std::string_view rest = line.substr(end);
            if (command == "param" || command == "tparam" || command == "retval") {
                rest = rest.starts_with('[') ? rest.substr(std::min(rest.find(']'), rest.size() - 1) + 1) : rest;
                startItem(command == "retval" ? "Returns" : "Parameters");
                block += "`" + std::string(takeWord(rest)) + "`:";
                add(rest);
                return;
            }
            if (command == "sa" || command == "see") {
                startItem("See also");
                add(rest);
                return;
            }
            static const std::map<std::string, std::string, std::less<>> titles = {
                {"returns", "Returns"}, {"return", "Returns"}, {"result", "Returns"}, {"note", "Note"}, {"warning", "Warning"}, {"since", "Since"},
                {"threadsafety", "Threads"}, {"deprecated", "Deprecated"}, {"remark", "Remark"}, {"remarks", "Remarks"}, {"attention", "Attention"},
                {"bug", "Bug"}, {"todo", "To do"}, {"pre", "Before"}, {"post", "Afterwards"}, {"author", "Author"}, {"version", "Version"}};
            if (const auto title = titles.find(command); title != titles.end()) {
                endGroup();
                block = "**" + title->second + ":**";
                add(rest);
                return;
            }
            static const std::vector<std::string_view> dropped = {"brief", "short", "details", "par", "name", "file", "headerfile", "internal"};
            static const std::vector<std::string_view> ignored = {"ingroup", "defgroup", "addtogroup", "category", "def", "fn", "struct", "enum", "union", "var",
                                                                  "typedef"};
            if (command.empty() || std::ranges::contains(ignored, command)) {
                return; // A brace that groups, or something for a tool.
            }
            if (std::ranges::contains(dropped, command)) {
                endGroup();
                add(rest);
                return;
            }
        } else if (line.starts_with("- ") || line.starts_with("* ") || line.starts_with("+ ")) {
            if (block.empty() || !block.starts_with("- ") || !group.empty()) {
                endGroup();
            } else {
                out += block + "\n";
                block.clear();
            }
            block = "- ";
            add(line.substr(2));
            return;
        } else if (line.starts_with("#")) {
            endGroup();
            out += std::string(line) + "\n\n";
            return;
        } else if (block.empty() && !group.empty()) {
            endGroup();
        }
        add(line);
    }

    /// Names become code, and what means something in Markdown does not.
    std::string inlineText(std::string_view text) {
        std::string result;
        for (size_t i = 0; i < text.size();) {
            const char c = text[i];
            if (c == '`') {
                isInCode = !isInCode;
                result += c;
                ++i;
            } else if (isInCode) {
                result += c;
                ++i;
            } else if ((c == '\\' || c == '@') && i + 1 < text.size() && std::isalpha(static_cast<unsigned char>(text[i + 1])) != 0 &&
                       (i == 0 || !isNameCharacter(text[i - 1]))) {
                size_t end = i + 1;
                while (end < text.size() && isNameCharacter(text[end])) {
                    ++end;
                }
                const std::string_view command = text.substr(i + 1, end - i - 1);
                std::string_view rest = text.substr(end);
                static const std::vector<std::string_view> marks = {"c", "p", "a", "e", "em", "b", "ref", "link", "endlink", "sa"};
                if (std::ranges::contains(marks, command)) {
                    const bool isWord = command != "endlink" && rest.starts_with(' ') && rest.size() > 1;
                    if (isWord) {
                        size_t length = std::min(rest.find_first_of(" ,;", 1), rest.size());
                        while (length > 2 && rest[length - 1] == '.') {
                            --length;
                        }
                        result += "`" + std::string(rest.substr(1, length - 1)) + "`";
                        end += length;
                    }
                } else {
                    result += text.substr(i, end - i);
                }
                i = end;
            } else if (isNameCharacter(c)) {
                size_t end = i;
                while (end < text.size() && isNameCharacter(text[end])) {
                    ++end;
                }
                const std::string_view word = text.substr(i, end - i);
                const bool isCalled = text.substr(end).starts_with("()");
                // Many functions of C have names that are words of English.
                const bool looksLikeName = isCalled || word.contains('_') || std::ranges::any_of(word.substr(1), [](char each) { return std::isupper(static_cast<unsigned char>(each)) != 0; });
                if (looksLikeName && (word.contains('_') || isName(word))) {
                    result += "`" + std::string(word) + (isCalled ? "()`" : "`");
                    end += isCalled ? 2 : 0;
                } else {
                    result += word;
                }
                i = end;
            } else if (text.substr(i).starts_with("**")) {
                result += "**"; // People do write this in comments, too.
                i += 2;
            } else {
                result += c == '*' || c == '<' ? std::string("\\") + c : std::string(1, c);
                ++i;
            }
        }
        return result;
    }
};

} // namespace

std::string markdownFromC(const std::string& comment, const std::function<bool(std::string_view)>& isName) { return CommentReader(isName).read(comment); }

} // namespace crucio
