#include "driver/Documentation.h"

#include "driver/Analysis.h"
#include "driver/Files.h"
#include "driver/Project.h"
#include "syntax/Comments.h"
#include "syntax/Format.h"
#include "text/Markdown.h"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>

namespace crucio {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view style = R"(:root {
  color-scheme: light dark;
  --back: #ffffff; --side: #f5f6f8; --line: #dfe2e8; --text: #1d2129; --quiet: #5c6575; --link: #1556b8;
  --keyword: #9a2393; --string: #1c6b2f; --number: #a14500; --type: #1556b8; --comment: #6a7282;
}
@media (prefers-color-scheme: dark) {
  :root {
    --back: #15171c; --side: #1c1f26; --line: #323743; --text: #dfe3ea; --quiet: #98a1b1; --link: #82b1ff;
    --keyword: #e08fdc; --string: #93d39f; --number: #f0ae7c; --type: #82b1ff; --comment: #8b94a5;
  }
}
* { box-sizing: border-box; }
body { margin: 0; background: var(--back); color: var(--text); font: 16px/1.55 system-ui, sans-serif; display: flex; min-height: 100vh; }
a { color: var(--link); text-decoration: none; }
a:hover { text-decoration: underline; }
nav { background: var(--side); border-right: 1px solid var(--line); padding: 1.25rem 1rem; width: 17rem; flex: none; }
nav .inside { position: sticky; top: 1.25rem; max-height: calc(100vh - 2.5rem); overflow-y: auto; }
nav .title { font-weight: 650; font-size: 1.1rem; color: var(--text); display: block; margin-bottom: .75rem; }
nav ul { list-style: none; margin: .75rem 0 0; padding: 0; }
nav li a { display: block; padding: .2rem .4rem; border-radius: .3rem; overflow-wrap: anywhere; }
nav li a.here { background: var(--line); color: var(--text); }
input { width: 100%; padding: .45rem .6rem; font: inherit; color: inherit; background: var(--back); border: 1px solid var(--line); border-radius: .4rem; }
main { padding: 1.5rem clamp(1rem, 4vw, 3rem) 4rem; flex: 1; min-width: 0; max-width: 60rem; }
h1 { font-size: 1.8rem; margin: 0 0 1rem; overflow-wrap: anywhere; }
h2 { font-size: 1.3rem; margin: 2.5rem 0 .75rem; padding-bottom: .3rem; border-bottom: 1px solid var(--line); }
h3 { font-size: 1.1rem; margin: 2rem 0 .5rem; }
h4, h5, h6 { margin: 1.25rem 0 .4rem; font-size: 1rem; }
code, pre { font-family: ui-monospace, "SF Mono", Consolas, monospace; font-size: .9em; }
:not(pre) > code { background: var(--side); padding: .1em .3em; border-radius: .25rem; overflow-wrap: anywhere; }
pre { background: var(--side); border: 1px solid var(--line); border-radius: .5rem; padding: .75rem .9rem; overflow-x: auto; line-height: 1.5; }
pre code { font-size: 1em; }
.member { margin-left: 1.25rem; }
.summary { width: 100%; border-collapse: collapse; }
.summary td:first-child { white-space: nowrap; width: 1%; padding-right: 1.5rem; }
.summary td { padding: .3rem .75rem .3rem 0; vertical-align: top; border-bottom: 1px solid var(--line); }
.table { overflow-x: auto; }
main .table table { border-collapse: collapse; }
main .table th, main .table td { border: 1px solid var(--line); padding: .3rem .6rem; text-align: left; vertical-align: top; }
blockquote { margin: 1rem 0; padding: 0 1rem; border-left: 3px solid var(--line); color: var(--quiet); }
.quiet { color: var(--quiet); }
.k { color: var(--keyword); } .s { color: var(--string); } .n { color: var(--number); } .t { color: var(--type); } .c { color: var(--comment); }
#results:empty { display: none; }
#results small { display: block; color: var(--quiet); }
@media (max-width: 48rem) {
  body { display: block; }
  nav { width: auto; border-right: 0; border-bottom: 1px solid var(--line); }
  nav .inside { position: static; max-height: none; }
  nav .modules { display: flex; flex-wrap: wrap; gap: .25rem; }
  .member { margin-left: 0; }
  .summary td { display: block; }
  .summary td:first-child { width: auto; white-space: normal; border-bottom: 0; padding-bottom: 0; }
}
)";

constexpr std::string_view search = R"(const field = document.getElementById("search");
const results = document.getElementById("results");
function show() {
  results.textContent = "";
  const words = field.value.toLowerCase().split(/\s+/).filter(Boolean);
  if (words.length === 0) return;
  const found = entries
    .filter(e => words.every(w => e[0].toLowerCase().includes(w) || e[2].toLowerCase().includes(w)))
    .sort((a, b) => rank(a, words[0]) - rank(b, words[0]))
    .slice(0, 30);
  for (const [name, url, summary] of found) {
    const item = document.createElement("li");
    const link = document.createElement("a");
    link.href = url;
    link.textContent = name;
    const text = document.createElement("small");
    text.textContent = summary;
    link.append(text);
    item.append(link);
    results.append(item);
  }
  if (found.length === 0) results.textContent = "Nothing has this name.";
}
function rank(entry, word) {
  const name = entry[0].toLowerCase();
  const last = name.slice(name.lastIndexOf(".") + 1);
  return last === word ? 0 : last.startsWith(word) ? 1 : last.includes(word) ? 2 : name.includes(word) ? 3 : 4;
}
field.addEventListener("input", show);
document.addEventListener("keydown", event => {
  if (event.key === "/" && document.activeElement !== field) { event.preventDefault(); field.focus(); }
});
)";

/// A module and what others can use of it.
struct Page {
    std::string name;
    std::string url;
    std::unique_ptr<SourceFile> file; ///< In the usual style.
    SyntaxTree tree;
    std::map<std::string, std::string, std::less<>> urls;         ///< Of names such as `List` and `List.append`.
    std::map<std::string, std::string, std::less<>> importedNames; ///< The modules behind the names of imports.
};

const Modifiers* modifiersOf(const Node* node) {
    switch (node->kind) {
    case NodeKind::FunctionDecl: return &as<FunctionDecl>(node)->modifiers;
    case NodeKind::StructDecl: return &as<StructDecl>(node)->modifiers;
    case NodeKind::EnumDecl: return &as<EnumDecl>(node)->modifiers;
    case NodeKind::InterfaceDecl: return &as<InterfaceDecl>(node)->modifiers;
    case NodeKind::AliasDecl: return &as<AliasDecl>(node)->modifiers;
    case NodeKind::GlobalDecl: return &as<GlobalDecl>(node)->modifiers;
    case NodeKind::FieldDecl: return &as<FieldDecl>(node)->modifiers;
    default: return nullptr;
    }
}

std::string_view nameOf(const Node* node) {
    switch (node->kind) {
    case NodeKind::FunctionDecl: return as<FunctionDecl>(node)->name.text;
    case NodeKind::StructDecl: return as<StructDecl>(node)->name.text;
    case NodeKind::EnumDecl: return as<EnumDecl>(node)->name.text;
    case NodeKind::InterfaceDecl: return as<InterfaceDecl>(node)->name.text;
    case NodeKind::AliasDecl: return as<AliasDecl>(node)->name.text;
    case NodeKind::GlobalDecl: return as<GlobalDecl>(node)->name.text;
    case NodeKind::FieldDecl: return as<FieldDecl>(node)->name.text;
    case NodeKind::VariantDecl: return as<VariantDecl>(node)->name.text;
    default: return {};
    }
}

List<Node*> membersOf(const Node* node) {
    switch (node->kind) {
    case NodeKind::StructDecl: return as<StructDecl>(node)->members;
    case NodeKind::EnumDecl: return as<EnumDecl>(node)->members;
    case NodeKind::InterfaceDecl: return as<InterfaceDecl>(node)->members;
    default: return {};
    }
}

/// Whether other modules can use something. The members of enums and interfaces
/// are as public as these are.
bool isPublic(const Node* node, const Node* owner = nullptr) {
    if (node->kind == NodeKind::VariantDecl || (owner != nullptr && owner->kind == NodeKind::InterfaceDecl)) {
        return true;
    }
    const Modifiers* const modifiers = modifiersOf(node);
    return modifiers != nullptr && modifiers->isPublic;
}

/// Everything public in a file, also inside of `extern "C"`.
std::vector<const Node*> publicItems(const SyntaxTree& tree) {
    std::vector<const Node*> result;
    const auto add = [&](const Node* node) {
        if (isPublic(node)) {
            result.push_back(node);
        }
    };
    for (const Node* item : tree.items) {
        if (const auto* outside = as<ExternBlock>(item)) {
            std::ranges::for_each(outside->members, add);
        } else {
            add(item);
        }
    }
    return result;
}

class Site {
public:
    Site(std::string title, std::string start) : title(std::move(title)), start(std::move(start)) {}

    /// Returns false if the file has errors, which are printed.
    bool add(const Module& module) {
        if (module.hasSyntaxErrors) {
            std::cerr << module.diagnostics.render(*module.file);
            return false;
        }
        Page& page = pages[module.name];
        page.name = module.name;
        page.url = module.name + ".html";
        page.file = std::make_unique<SourceFile>(module.file->path(), format(module.tree));
        Diagnostics ignored;
        parse(*page.file, ignored, page.tree);
        for (const auto& [import, target] : module.imports) {
            if (const auto* each = as<ImportDecl>(import); each != nullptr && target != nullptr) {
                page.importedNames[std::string(each->alias ? each->alias.text : each->path.back().text)] = target->name;
            }
        }
        for (const Node* item : publicItems(page.tree)) {
            const std::string name(nameOf(item));
            page.urls[name] = page.url + "#" + name;
            for (const Node* member : membersOf(item)) {
                if (isPublic(member, item)) {
                    const std::string whole = name + "." + std::string(nameOf(member));
                    page.urls[whole] = page.url + "#" + whole;
                }
            }
        }
        return true;
    }

    bool write(const fs::path& folder) {
        std::error_code failure;
        fs::create_directories(folder, failure);
        std::string entries = "const entries = [\n";
        for (const auto& [name, page] : pages) {
            entries += entry(name, page.url, firstSentence(documentationOfFile(page.tree).text));
        }
        for (const auto& [name, page] : pages) {
            if (!writeFile(folder / page.url, wrap(name, contentOf(page, entries), &page))) {
                return false;
            }
        }
        return writeFile(folder / "index.html", wrap(title, contentOfStart(), nullptr)) && writeFile(folder / "style.css", style) &&
               writeFile(folder / "search.js", entries + "];\n" + std::string(search));
    }

private:
    std::string title;
    std::string start; ///< In Markdown, for the first page.
    std::map<std::string, Page, std::less<>> pages;

    static bool writeFile(const fs::path& path, std::string_view text) {
        std::ofstream file(path, std::ios::binary);
        if (!(file << text).flush()) {
            return fail("cannot write '" + path.generic_string() + "'");
        }
        return true;
    }

    /// A text as it is written in JavaScript.
    static std::string quoted(std::string_view text) {
        std::string out = "\"";
        for (const char c : text) {
            if (c == '"' || c == '\\') {
                out += '\\';
            }
            // No text may end the script that it is in.
            out += c == '<' ? "\\u003c" : static_cast<unsigned char>(c) < 0x20 ? " " : std::string(1, c);
        }
        return out + "\"";
    }

    static std::string entry(const std::string& name, const std::string& url, const std::string& summary) {
        return "  [" + quoted(name) + ", " + quoted(url) + ", " + quoted(summary) + "],\n";
    }

    std::string wrap(const std::string& heading, const std::string& content, const Page* here) const {
        std::string out = "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
                          "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>" +
                          escapeHtml(here == nullptr ? title : heading + " - " + title) +
                          "</title>\n<link rel=\"stylesheet\" href=\"style.css\">\n</head>\n<body>\n<nav><div class=\"inside\">\n"
                          "<a class=\"title\" href=\"index.html\">" +
                          escapeHtml(title) +
                          "</a>\n<input id=\"search\" type=\"search\" placeholder=\"Search\" aria-label=\"Search\">\n<ul id=\"results\"></ul>\n"
                          "<ul class=\"modules\">\n";
        for (const auto& [name, page] : pages) {
            out += "<li><a " + std::string(&page == here ? "class=\"here\" " : "") + "href=\"" + escapeHtml(page.url) + "\">" +
                   escapeHtml(name) + "</a></li>\n";
        }
        return out + "</ul>\n</div></nav>\n<main>\n<h1>" + escapeHtml(heading) + "</h1>\n" + content +
               "</main>\n<script src=\"search.js\"></script>\n</body>\n</html>\n";
    }

    // ------------------------------------------------------------ names

    /// Where a name with these parts is described, or nothing. `owner` is the type whose
    /// documentation has the name.
    std::string find(const Page& page, std::string_view owner, std::string_view name) const {
        const auto in = [](const Page& where, std::string_view what) {
            const auto found = where.urls.find(what);
            return found != where.urls.end() ? found->second : std::string();
        };
        if (!owner.empty()) {
            if (const std::string url = in(page, std::string(owner) + "." + std::string(name)); !url.empty()) {
                return url;
            }
        }
        if (const std::string url = in(page, name); !url.empty()) {
            return url;
        }
        // `files.openFile` and `std.files.openFile`
        for (size_t end = name.size(); end != std::string_view::npos && end != 0; end = name.rfind('.', end - 1)) {
            const std::string_view module = name.substr(0, end);
            const auto alias = page.importedNames.find(module);
            const auto found = pages.find(alias != page.importedNames.end() ? std::string_view(alias->second) : module);
            if (found != pages.end()) {
                return end == name.size() ? found->second.url : in(found->second, name.substr(end + 1));
            }
        }
        return {};
    }

    static bool isNameCharacter(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

    /// Code in a text, which is a link if it is a name that is known.
    std::string inlineCode(const Page& page, std::string_view owner, std::string_view text) const {
        size_t end = 0;
        while (end < text.size() && (isNameCharacter(text[end]) || (text[end] == '.' && end > 0 && end + 1 < text.size() && isNameCharacter(text[end + 1])))) {
            ++end;
        }
        const std::string_view rest = text.substr(end);
        const bool isName = rest.empty() || rest.starts_with('(') || rest.starts_with('<');
        const std::string url = isName && end != 0 ? find(page, owner, text.substr(0, end)) : "";
        const std::string code = "<code>" + escapeHtml(text) + "</code>";
        return url.empty() ? code : "<a href=\"" + escapeHtml(url) + "\">" + code + "</a>";
    }

    static std::string_view colorOf(const Token& token, std::string_view text) {
        switch (token.kind) {
        case TokenKind::String:
        case TokenKind::RawString:
        case TokenKind::Character: return "s";
        case TokenKind::Integer:
        case TokenKind::Float: return "n";
        case TokenKind::Attribute: return "k";
        case TokenKind::Name: {
            static const std::set<std::string_view> types = {"bool", "never", "void", "string", "usize", "isize", "vector", "float16", "float32",
                                                              "float64", "float128", "char8", "char16", "char32", "int8", "int16", "int32",
                                                              "int64", "int128", "uint8", "uint16", "uint32", "uint64", "uint128"};
            return types.contains(text) || std::isupper(static_cast<unsigned char>(text[0])) != 0 ? "t" : "";
        }
        default: return isKeyword(token.kind) ? "k" : "";
        }
    }

    /// Some tokens of a file, with colors and links.
    std::string code(const Page& page, const SyntaxTree& tree, uint32_t first, uint32_t end, std::string_view owner, bool hasComments) const {
        const auto& tokens = tree.source.tokens;
        const SourceFile& file = *tree.file;
        std::string out;
        const size_t margin = first < end ? file.lineColumn(tokens[first].range.begin).column - 1 : 0;
        std::string path; // `files.openFile` up to here.
        const auto space = [&](uint32_t begin, uint32_t stop) {
            for (std::string_view rest = file.text({begin, stop}); !rest.empty();) {
                const size_t next = std::min(rest.find('\n'), rest.size());
                const std::string_view line = rest.substr(0, next);
                const bool isComment = line.find_first_not_of(" \t") != std::string_view::npos;
                if (hasComments || !isComment) {
                    out += isComment ? "<span class=\"c\">" + escapeHtml(line) + "</span>" : std::string(line);
                }
                rest.remove_prefix(next);
                if (!rest.empty()) {
                    out += '\n';
                    rest.remove_prefix(1);
                    rest.remove_prefix(std::min({margin, rest.find_first_not_of(' '), rest.size()}));
                }
            }
        };
        for (uint32_t i = first; i < end; ++i) {
            const Token& token = tokens[i];
            if (i != first) {
                space(tokens[i - 1].range.end, token.range.begin);
            }
            const std::string_view text = file.text(token.range);
            const std::string_view color = colorOf(token, text);
            std::string piece = escapeHtml(text);
            if (!color.empty()) {
                piece = "<span class=\"" + std::string(color) + "\">" + piece + "</span>";
            }
            if (token.kind == TokenKind::Name) {
                const bool isMember = i > first && tokens[i - 1].kind == TokenKind::Dot;
                path = isMember ? path + "." + std::string(text) : std::string(text);
                // The name that this declares is not a link to itself.
                const std::string url = isMember && path.starts_with('.') ? "" : find(page, "", path);
                if (!url.empty() && url != page.url + "#" + std::string(owner)) {
                    piece = "<a href=\"" + escapeHtml(url) + "\">" + piece + "</a>";
                }
            } else if (token.kind != TokenKind::Dot) {
                path.clear();
            }
            out += piece;
        }
        return out;
    }

    /// A block of code in a text. Every token in it gets a color.
    std::string sampleCode(const Page& page, std::string_view text, std::string_view language) const {
        if (language != "crucio") {
            return "<pre><code>" + escapeHtml(text) + "</code></pre>\n";
        }
        const SourceFile file("", std::string(text));
        Diagnostics ignored;
        SyntaxTree tree;
        tree.file = &file;
        tree.source = lex(file, ignored);
        const auto end = static_cast<uint32_t>(tree.source.tokens.size()) - 1;
        const std::string inside = code(page, tree, 0, end, "", true);
        // Comments before the first and after the last token are not between two of them.
        const uint32_t begin = tree.source.tokens.front().range.begin;
        const uint32_t stop = end == 0 ? begin : tree.source.tokens[end - 1].range.end;
        return "<pre><code>" + comment(file.text().substr(0, begin)) + inside + comment(file.text().substr(stop)) + "</code></pre>\n";
    }

    static std::string comment(std::string_view text) {
        return text.find_first_not_of(" \n") == std::string_view::npos ? "" : "<span class=\"c\">" + escapeHtml(text) + "</span>";
    }

    std::string html(const Page& page, std::string_view owner, const std::string& text) const {
        const CodeWriter writer{.name = [&](std::string_view each) { return inlineCode(page, owner, each); },
                                .block = [&](std::string_view each, std::string_view language) { return sampleCode(page, each, language); }};
        return markdownToHtml(text, writer);
    }

    // ------------------------------------------------------------ pages

    std::string contentOfStart() const {
        static const Page none;
        std::string out = html(none, "", start) + "<h2>Modules</h2>\n<table class=\"summary\">\n";
        for (const auto& [name, page] : pages) {
            out += "<tr><td><a href=\"" + escapeHtml(page.url) + "\"><code>" + escapeHtml(name) + "</code></a></td><td>" +
                   inlineHtml(page, "", firstSentence(documentationOfFile(page.tree).text)) + "</td></tr>\n";
        }
        return out + "</table>\n";
    }

    /// A single sentence, without a paragraph around it.
    std::string inlineHtml(const Page& page, std::string_view owner, const std::string& text) const {
        std::string out = html(page, owner, text);
        if (out.starts_with("<p>")) {
            out = out.substr(3, out.rfind("</p>") - 3);
        }
        return out;
    }

    /// What a declaration looks like, without the body of a function or the members of a type.
    std::string signature(const Page& page, const Node* node, std::string_view name) const {
        uint32_t end = node->endToken;
        const auto& tokens = page.tree.source.tokens;
        const List<Node*> members = membersOf(node);
        const bool isType = node->kind == NodeKind::StructDecl || node->kind == NodeKind::EnumDecl || node->kind == NodeKind::InterfaceDecl;
        if (const auto* function = as<FunctionDecl>(node); function != nullptr && function->body != nullptr) {
            end = function->body->firstToken;
        } else if (isType) {
            end = members.empty() ? node->endToken - 1 : members.front()->firstToken;
            while (tokens[end].kind != TokenKind::LeftBrace) {
                --end;
            }
        } else if (tokens[end - 1].kind == TokenKind::Semicolon) {
            --end;
        }
        std::string out = "<pre><code>" + code(page, page.tree, node->firstToken, end, name, false);
        if (isType) {
            std::string inside;
            bool hasMore = false;
            for (const Node* member : members) {
                if (member->kind == NodeKind::FunctionDecl) {
                    continue;
                }
                if (!isPublic(member, node)) {
                    hasMore = true;
                    continue;
                }
                uint32_t stop = member->endToken;
                if (tokens[stop - 1].kind == TokenKind::Semicolon) {
                    --stop;
                }
                inside += "    " + code(page, page.tree, member->firstToken, stop, name, false) + (member->kind == NodeKind::VariantDecl ? ",\n" : ";\n");
            }
            if (hasMore && !inside.empty()) {
                inside += "    <span class=\"c\">// Other fields are private.</span>\n";
            }
            out += inside.empty() ? "" : " {\n" + inside + "}";
        }
        return out + "</code></pre>\n";
    }

    std::string describe(const Page& page, const Node* node, const std::string& name, std::string_view owner, std::string& entries) const {
        const std::string text = documentationBefore(page.tree, node->firstToken).text;
        const std::string whole = owner.empty() ? name : std::string(owner) + "." + name;
        entries += entry(page.name + "." + whole, page.url + "#" + whole, firstSentence(text));
        std::string out = "<section id=\"" + escapeHtml(whole) + "\"" + (owner.empty() ? "" : " class=\"member\"") + ">\n<h3><a href=\"#" +
                          escapeHtml(whole) + "\">" + escapeHtml(name) + "</a></h3>\n" + signature(page, node, whole);
        const std::string_view inside = owner.empty() && !membersOf(node).empty() ? std::string_view(name) : owner;
        out += html(page, inside, text);

        // Fields and variants stand in the code above, so only those with a text come again.
        std::string details;
        std::string methods;
        for (const Node* member : membersOf(node)) {
            if (!isPublic(member, node)) {
                continue;
            }
            const std::string part(nameOf(member));
            if (member->kind == NodeKind::FunctionDecl) {
                methods += describe(page, member, part, name, entries);
                continue;
            }
            const std::string about = documentationBefore(page.tree, member->firstToken).text;
            const std::string id = name + "." + part;
            entries += entry(page.name + "." + id, page.url + "#" + id, firstSentence(about));
            details += "<li id=\"" + escapeHtml(id) + "\"><code>" + escapeHtml(part) + "</code>" + (about.empty() ? "" : ": " + inlineHtml(page, name, about)) +
                       "</li>\n";
        }
        out += details.empty() ? "" : "<ul>\n" + details + "</ul>\n";
        return out + "</section>\n" + methods;
    }

    std::string contentOf(const Page& page, std::string& entries) const {
        const std::vector<const Node*> items = publicItems(page.tree);
        std::string out = html(page, "", documentationOfFile(page.tree).text);
        const auto group = [&](const char* heading, std::initializer_list<NodeKind> kinds) {
            std::string inside;
            for (const Node* item : items) {
                if (std::ranges::find(kinds, item->kind) == kinds.end()) {
                    continue;
                }
                inside += describe(page, item, std::string(nameOf(item)), "", entries);
            }
            if (!inside.empty()) {
                out += "<h2>" + std::string(heading) + "</h2>\n" + inside;
            }
        };
        if (items.size() > 3) {
            std::string rows;
            for (const size_t part : {0, 1, 2}) { // Types come first, then functions and values.
                for (const Node* item : items) {
                    if (part == (item->kind == NodeKind::FunctionDecl ? 1U : item->kind == NodeKind::GlobalDecl ? 2U : 0U)) {
                        const std::string name = escapeHtml(nameOf(item));
                        rows += "<tr><td><a href=\"#" + name + "\"><code>" + name + "</code></a></td><td>" +
                                inlineHtml(page, "", firstSentence(documentationBefore(page.tree, item->firstToken).text)) + "</td></tr>\n";
                    }
                }
            }
            out += "<table class=\"summary\">\n" + rows + "</table>\n";
        }
        group("Types", {NodeKind::StructDecl, NodeKind::EnumDecl, NodeKind::InterfaceDecl, NodeKind::AliasDecl});
        group("Functions", {NodeKind::FunctionDecl});
        group("Values", {NodeKind::GlobalDecl});
        return out + (items.empty() ? "<p class=\"quiet\">Nothing in this module is public.</p>\n" : "");
    }
};

struct Request {
    fs::path output;
    std::string projectFolder;
    std::string source;
    bool isLibrary = false;
};

bool parse(const std::vector<std::string>& arguments, Request& request) {
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::string& argument = arguments[i];
        if (argument == "--library") {
            request.isLibrary = true;
        } else if (argument == "-o" || argument == "--project") {
            if (i + 1 == arguments.size()) {
                return fail("'" + argument + "' needs a value");
            }
            (argument == "-o" ? request.output = arguments[i + 1] : fs::path(request.projectFolder = arguments[i + 1]));
            ++i;
        } else if (argument.starts_with("-")) {
            return fail("unknown option '" + argument + "'");
        } else if (request.source.empty()) {
            request.source = argument;
        } else {
            return fail("give one Crucio file, which imports the others");
        }
    }
    return true;
}

} // namespace

int writeDocumentation(const std::vector<std::string>& arguments) {
    Request request;
    if (!parse(arguments, request)) {
        return 2;
    }
    std::deque<ModuleSet> sets; // One for each program, which share most files.
    std::string title = "Crucio standard library";
    std::string start = "Everything here is a part of the compiler. `import std.console;` makes a module available.";
    fs::path folder = "documentation";
    ProjectGraph graph;
    const auto read = [&](const std::string& path, std::string& text) {
        if (request.isLibrary && path == "library.cru") {
            text = importWholeLibrary();
            return true;
        }
        return readSource(path, text);
    };
    const auto load = [&](const std::string& path, const Package* package) {
        return loadModules(path, read, sets.emplace_back(), package) || fail("cannot read '" + path + "'");
    };
    if (request.isLibrary) {
        load("library.cru", nullptr);
    } else if (!request.source.empty()) {
        if (!load(request.source, nullptr)) {
            return 1;
        }
        title = fs::path(request.source).stem().string();
        start.clear();
    } else {
        const std::optional<fs::path> found = findProject(request.projectFolder.empty() ? "." : request.projectFolder);
        if (!found) {
            fail("give a Crucio file, or go to a folder with a 'project.cru'; '--library' is for the standard library");
            return 1;
        }
        if (!loadProject(*found, TargetOptions(), graph)) {
            return 1;
        }
        title = graph.project.name + " " + graph.project.version;
        start.clear();
        readSource((*found / "README.md").string(), start);
        if (start.starts_with("# ")) { // The page has a title already.
            start = start.substr(std::min(start.find('\n'), start.size()));
        }
        folder = *found / "build" / "documentation";
        for (const ProjectOutput& output : graph.project.outputs) {
            if (!load(output.source, &graph.packages.front())) {
                return 1;
            }
        }
    }
    Site site(title, start);
    std::set<std::string> done;
    bool isGood = true;
    for (const ModuleSet& set : sets) {
        const Module& main = set.modules.front();
        for (const Module& module : set.modules) {
            const bool isWanted = request.isLibrary ? module.isLibrary && module.name.starts_with("std.") : !module.isLibrary && module.package == main.package;
            if (isWanted && done.insert(module.name).second) {
                isGood &= site.add(module);
            }
        }
    }
    folder = request.output.empty() ? folder : request.output;
    if (!isGood || !site.write(folder)) {
        return 1;
    }
    std::cout << "wrote " << (folder / "index.html").generic_string() << '\n';
    return 0;
}

} // namespace crucio
