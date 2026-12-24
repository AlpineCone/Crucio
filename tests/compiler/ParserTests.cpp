// Tests of the lexer and the parser. Run without arguments.
//
// parserTests --verdicts statements reads code from standard input, one case per
// line, and prints 1 for each that parses and 0 for each that does not. With
// `start` in place of `statements`, the lines are declarations. compare-parsers in tools uses it.

#include "syntax/Parser.h"

#include <format>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace crucio;

int checks = 0;
int failures = 0;

void expect(bool condition, const std::string& message) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << message << "\n\n";
    }
}

struct Result {
    bool ok;
    std::string messages;
    std::string tree;
};

Result parseText(const std::string& text, ParseMode mode) {
    const SourceFile file("test.cru", text);
    Diagnostics diagnostics;
    SyntaxTree tree;
    parse(file, diagnostics, tree, mode);
    return {!diagnostics.hasErrors(), diagnostics.render(file), dump(tree)};
}

std::string readFile(const std::string& path) {
    std::ifstream stream(std::string(CRUCIO_ROOT "/") + path, std::ios::binary);
    std::stringstream buffer;
    buffer << stream.rdbuf();
    expect(!buffer.str().empty(), "cannot read " + path);
    return buffer.str();
}

std::vector<std::string> readCases(const std::string& path) {
    std::vector<std::string> cases;
    std::istringstream lines(readFile(path));
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty() && !line.starts_with("//")) {
            cases.push_back(line);
        }
    }
    return cases;
}

struct Sample {
    std::string text;
    ParseMode mode;
    std::string origin;
};

/// Every Crucio sample in the language reference.
std::vector<Sample> readReference() {
    std::vector<Sample> samples;
    std::istringstream lines(readFile("docs/reference.md"));
    bool inside = false;
    int number = 0;
    for (std::string line; std::getline(lines, line);) {
        ++number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (inside && line == "```") {
            inside = false;
        } else if (inside) {
            samples.back().text += line + "\n";
        } else if (line == "```crucio" || line == "```crucio-statements") {
            inside = true;
            samples.push_back({"", line == "```crucio" ? ParseMode::File : ParseMode::Statements,
                               std::format("docs/reference.md:{}", number)});
        }
    }
    return samples;
}

void testGrammarCases() {
    for (const std::string& text : readCases("tests/grammar/accept.txt")) {
        const Result result = parseText(text, ParseMode::Statements);
        expect(result.ok, "should parse: " + text + "\n" + result.messages);
        expect(!result.tree.contains("<error>"), "error in the tree of: " + text);
    }
    for (const std::string& text : readCases("tests/grammar/declarations.txt")) {
        const Result result = parseText(text, ParseMode::File);
        expect(result.ok, "should parse: " + text + "\n" + result.messages);
    }
    for (const std::string& text : readCases("tests/grammar/reject.txt")) {
        expect(!parseText(text, ParseMode::Statements).ok, "should not parse: " + text);
    }
}

void testReference() {
    const std::vector<Sample> samples = readReference();
    expect(samples.size() > 25, "the reference has its samples");
    for (const Sample& sample : samples) {
        const Result result = parseText(sample.text, sample.mode);
        expect(result.ok, sample.origin + " should parse\n" + result.messages);
    }
}

void testTrees() {
    struct Case {
        std::string text;
        std::string tree;
    };
    const Case cases[] = {
        {"val x = a + b * c - d;", "(local x (- (+ a (* b c)) d))"},
        {"val x = a & b == c;", "(local x (== (& a b) c))"},
        {"val x = a || b && c;", "(local x (|| a (&& b c)))"},
        {"val x = a ?? b ?? c;", "(local x (?? a (?? b c)))"},
        {"val x = a << 1 >> 2;", "(local x (>> (<< a 1) 2))"},
        {"x >>= 1;", "(>>= x 1)"},
        {"val x = -a.b;", "(local x (- (member a b)))"},
        {"val x = try f().g;", "(local x (try (member (call f) g)))"},
        {"val x = a * *b;", "(local x (* a (* b)))"},
        {"*Node p = x;", "(local (* Node) p x)"},
        {"*p = x;", "(= (* p) x)"},
        {"?*[]int32 v = x;", "(local (? (* ([] int32))) v x)"},
        {"??int32 v = x;", "(local (? (? int32)) v x)"},
        {"*Node(int32) f = g;", "(local (function (* Node) int32) f g)"},
        {"?(*Node(int32)) f = null;", "(local (? (function (* Node) int32)) f null)"},
        {"E!*T(U) f = g;", "(local (function (! E (* T)) U) f g)"},
        {"List<List<int32>> x = y;", "(local (type List (type List int32)) x y)"},
        {"f(a < b, c > (d));", "(call f (call (generic a b c) d))"},
        {"f(a < b, c > .d);", "(call f (member (generic a b c) d))"},
        {"f(a < b, c > d);", "(call f (< a b) (> c d))"},
        {"f(a < b, c > -d);", "(call f (< a b) (> c (- d)))"},
        {"f((a < b), c > (d));", "(call f (< a b) (> c d))"},
        {"val f = *Node(int32 k) { };",
         "(local f (inline (* Node) (parameters (parameter int32 k)) (block)))"},
        {"val x = if (a) b else if (c) d else e;", "(local x (if a b (if c d e)))"},
        {"for (i, *var x in xs) { }", "(for i, *var x xs (block))"},
        {"for (i in a..=b + 1) { }", "(for i (..= a (+ b 1)) (block))"},
        {"a: while (b) { break a; }", "(while a: b (block (break a)))"},
        {"val x = f() catch (e) 0;", "(local x (catch (call f) e 0))"},
        {"try f() catch (e) { };", "(catch (try (call f)) e (block))"},
        {"val s = a[..n];", "(local s (slice a .. n))"},
        {"switch (x) { .A(r), 1..=2 => f(), else => { } }",
         "(switch x (case (.A r) (..= 1 2) => (call f)) (case else => (block)))"},
        {"val x = a ?? return;", "(local x (?? a (return)))"},
        {"val e = event.type;", "(local e (member event type))"},
    };
    for (const Case& test : cases) {
        const Result result = parseText(test.text, ParseMode::Statements);
        expect(result.ok && result.tree == test.tree + "\n",
               std::format("tree of: {}\n  wanted {}\n  got    {}{}", test.text, test.tree,
                           result.tree, result.messages));
    }
}

void testMessages() {
    struct Case {
        std::string text;
        ParseMode mode;
        /// Each must appear, and the number of errors must match.
        std::vector<std::string> parts;
        int count = 1;
    };
    constexpr auto statements = ParseMode::Statements;
    constexpr auto file = ParseMode::File;
    const Case cases[] = {
        {"i++;", statements, {"1:2", "no '++'", "+= 1"}},
        {"x = i++;", statements, {"no '++'"}},
        {"f(;\ng() h();\nval x = ;", statements, {"1:3", "2:6", "3:9"}, 3},
        {"if (a = b) { f(); 5; }", statements, {"cannot assign", "1:19"}, 2},
        {"int32* p = q;", statements, {"comes first", "write '*int32 p'"}},
        {"int32 x[4] = y;", statements, {"[4]int32"}},
        {"int32 x;", statements, {"'x' needs a value"}},
        {"var x;", statements, {"'x' needs a value"}},
        {"val int32 x = 1;", statements, {"leave out 'val'"}},
        {"if (a = b) { }", statements, {"a condition cannot assign", "'=='"}},
        {"if (a) b();", statements, {"always has braces"}},
        {"val x = a ? b : c;", statements, {"no '? :'"}},
        {"val x = a < b < c;", statements, {"cannot be chained"}},
        {"val x = 1 + if (a) b else c;", statements, {"parentheses"}},
        {"a == b;", statements, {"not a statement"}},
        {"val x = 1", statements, {"1:10", "expected ';'"}},
        {"val x = 012;", statements, {"cannot start with 0", "0o"}},
        {"val x = \"abc;\nval y = 1;", statements, {"never closed"}},
        {"val x = '';", statements, {"cannot be empty"}},
        {"val x = 'ab';", statements, {"holds one character"}},
        {"val x = '\\u{D800}';", statements, {"not a Unicode code point"}},
        {"val x = \"\\q\";", statements, {"unknown escape"}},
        {"val x = \xC3\x28;", statements, {"not valid UTF-8"}},
        {"/* a", statements, {"comment is never closed"}},
        {"val val = 1;", statements, {"'val' is a keyword"}},
        // One mistake gives one error, and what follows is still checked.
        {"val x = ;\nval y = ;\nf();", statements, {"1:9", "2:9"}, 2},
        {"void f() { x y z }\nvoid g() { val = 1; }", file, {"1:", "2:"}, 2},
        {"void f() { g(; }\nvoid h() { }", file, {"1:14"}},
        {"struct A { int32 x int32 y; }\nvoid h() { 5; }", file, {"1:19", "2:12"}, 2},
        {"void f() {", file, {"1:10", "never closed"}},
        {"enum E { A, void f(self) { } B }", file, {"before its methods"}},
        {"union U { void f() { } }", file, {"a union has no methods"}},
        {"interface I { void f(self) { } }", file, {"no body"}},
        {"void f(var int32 x) { }", file, {"cannot be mutable"}},
        {"void f() { void g() { } }", file, {"inside a function"}},
        {"void f() { for (int32 i = 0; i < 9; i++) { } g(); 5; }", file, {"three-part", "1:51"}, 2},
        {"extern \"C\" { import a; }", file, {"not allowed inside 'extern'"}},
    };
    for (const Case& test : cases) {
        const Result result = parseText(test.text, test.mode);
        bool good = true;
        for (const std::string& part : test.parts) {
            good &= result.messages.contains(part);
        }
        int count = 0;
        for (size_t at = 0; (at = result.messages.find(": error: ", at)) != std::string::npos; ++at) {
            ++count;
        }
        expect(good && count == test.count,
               std::format("messages for: {}\n{}", test.text, result.messages));
    }
}

/// Input that would exhaust the stack or take forever in a careless parser.
void testExtremes() {
    const auto repeat = [](std::string_view piece, int count) {
        std::string text;
        for (int i = 0; i < count; ++i) {
            text += piece;
        }
        return text;
    };
    constexpr int many = 20'000;
    for (const char* piece : {"(", "[", "{", "f(", "-", "*", "?", "!", "a<", "a.", "a+", "a ?? ", "[]",
                              "if (a) { } else ", "if (a) ", "switch (a) { 1 => ", "struct { ",
                              "void() { ", "f()", "x catch (e) ", "try ", ";", "}", ")", "a(b(", "@a ",
                              "int32(", "a: ", ".a(", "\"", "'", "/*", "comptime ", "else "}) {
        for (const char* prefix : {"", "val x = ", "[a"}) {
            for (const ParseMode mode : {ParseMode::File, ParseMode::Statements}) {
                parseText(prefix + repeat(piece, many), mode);
                ++checks;
            }
        }
    }
    // A tall tree inside a tall tree, although no single part is over a limit.
    std::string tall = "a";
    for (int i = 0; i < 100; ++i) {
        tall = "(" + tall + repeat(" + b", 500) + ")";
    }
    expect(!parseText("val x = " + tall + ";", ParseMode::Statements).ok, "a tall tree is refused");
    expect(parseText("val x = a" + repeat(" + b", 1500) + ";", ParseMode::Statements).ok,
           "a sum of 1500 parts parses");
    const std::string nested = "val x = " + repeat("(", 200) + "1" + repeat(")", 200) + ";";
    expect(parseText(nested, ParseMode::Statements).ok, "200 nested parentheses parse");
}

/// Damages good code at random. Any crash, hang or sanitizer report fails.
void testDamaged() {
    std::vector<Sample> samples = readReference();
    for (const std::string& text : readCases("tests/grammar/accept.txt")) {
        samples.push_back({text, ParseMode::Statements, ""});
    }
    for (const std::string& text : readCases("tests/grammar/declarations.txt")) {
        samples.push_back({text, ParseMode::File, ""});
    }
    constexpr std::string_view pieces[] = {"(", ")", "[", "]", "{", "}", "<", ">", ",", ";", "=", "*",
                                           "?", "!", "&", ".", "..", ":", "\"", "'", "@", "/*", "\xFF",
                                           " var ", " if ", " else ", " switch ", " self ", " val ",
                                           " struct ", " a ", " catch ", "0x", "\\", "\n", "=>"};
    std::mt19937 random(20261222);
    const auto below = [&](size_t limit) { return static_cast<size_t>(random()) % limit; };
    for (int round = 0; round < 300; ++round) {
        for (const Sample& sample : samples) {
            std::string text = sample.text;
            for (size_t edits = 1 + below(4); edits > 0 && !text.empty(); --edits) {
                const size_t at = below(text.size());
                switch (below(3)) {
                case 0: text.erase(at, 1 + below(8)); break;
                case 1: text.insert(at, pieces[below(std::size(pieces))]); break;
                default: text.insert(at, text.substr(below(text.size()), below(24))); break;
                }
            }
            parseText(text, sample.mode);
            ++checks;
        }
    }
}

int printVerdicts(ParseMode mode) {
    for (std::string line; std::getline(std::cin, line);) {
        std::cout << parseText(line, mode).ok << '\n';
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--verdicts") {
        return printVerdicts(std::string_view(argv[2]) == "start" ? ParseMode::File
                                                                  : ParseMode::Statements);
    }
    testGrammarCases();
    testReference();
    testTrees();
    testMessages();
    testExtremes();
    testDamaged();
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
