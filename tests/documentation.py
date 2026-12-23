#!/usr/bin/env python3
"""Tests `crucio doc`, and that `crucio test` runs the code in documentation.

usage: documentation.py <crucio>
"""

import html.parser
import pathlib
import subprocess
import sys
import tempfile

compiler = str(pathlib.Path(sys.argv[1]).resolve())
problems = []
checks = 0

PROJECT = """Project project = Project {
    name = "garden",
    version = "1.2.0",
    outputs = [Output { name = "garden" }],
};
"""
README = "# Garden\n\nPlants & <b>more</b>, see `plants` and `plants.Plant.grow`.\n"
MAIN = """// Where the program starts.

import plants;

void main() {
    var plant = plants.Plant { height = 1 };
    plant.grow(2);
}
"""
PLANTS = """// Everything about plants.
// Heights are in centimeters.

import std.console;

/// Something that grows. Its *height* is never **negative**, and `height` says it.
///
/// | Part | Meaning |
/// |---|---|
/// | `a \\| b` | one of `Kind.Tree` or `Missing` |
///
/// 1. First
/// 2. Second
///    with more text
///
///    - inner
///
/// > A [link](https://example.org/a_b_c), and [another](javascript:alert) one.
///
/// ```crucio
/// var plant = plants.Plant { height = 3 }; // A comment
/// plant.grow(2);
/// expect(plant.height == 5);
/// ```
pub struct Plant {
    /// In centimeters.
    pub int32 height;
    int32 secret = 1;

    /// Adds to the height. See `tallest`, `Plant.height` and `noSuchName()`.
    ///
    /// ```crucio
    /// import std.console;
    /// import plants;
    ///
    /// int32 twice(int32 x) { return 2 * x; }
    ///
    /// void main() {
    ///     var plant = plants.Plant { height = twice(1) };
    ///     plant.grow(1);
    ///     console.printLine("{plant.height}");
    /// }
    /// ```
    pub void grow(*var self, int32 by) { self.height += by; }

    void hide(*self) { console.printLine("{self.secret}"); }
}

/// What kind it is.
pub enum Kind {
    Tree,
    /// A small one.
    Bush(int32 branches),
}

/// The tallest one, or null for none.
///
/// ```text
/// This is no code & stays <as> it is.
/// ```
pub ?Plant tallest([]Plant plants, Kind _ = .Tree) {
    var ?Plant best = null;
    for (plant in plants) {
        val current = best;
        if (current == null || current.height < plant.height) { best = plant; }
    }
    return best;
}

void hiddenFunction() {}

test "a real one" { expect(tallest([]) == null); }
"""


def crucio(folder, *arguments):
    result = subprocess.run([compiler, *arguments], cwd=folder, capture_output=True, text=True, encoding="utf-8", timeout=100)
    return result.returncode, result.stdout + result.stderr


def expect(name, is_good, shown=""):
    global checks
    checks += 1
    if not is_good:
        problems.append(f"{name}: {shown}")


class Page(html.parser.HTMLParser):
    """Collects the names and links of a page, and checks that its tags are closed."""

    def __init__(self, path):
        super().__init__()
        self.path = path
        self.names, self.links, self.open = set(), [], []
        self.feed(path.read_text(encoding="utf-8"))
        expect(f"{path.name} has open tags", not self.open, self.open)

    def handle_starttag(self, tag, attributes):
        attributes = dict(attributes)
        if "id" in attributes:
            expect(f"{self.path.name} has a name twice", attributes["id"] not in self.names, attributes["id"])
            self.names.add(attributes["id"])
        if "href" in attributes:
            self.links.append(attributes["href"])
        if tag not in ("meta", "link", "input"):
            self.open.append(tag)

    def handle_endtag(self, tag):
        expect(f"{self.path.name} closes the wrong tag", self.open and self.open.pop() == tag, tag)


def check_site(folder):
    pages = {path.name: Page(path) for path in folder.glob("*.html")}
    for name, page in pages.items():
        for link in page.links:
            target, _, anchor = link.partition("#")
            if ":" in target:
                continue
            exists = (folder / (target or name)).exists() and (not anchor or anchor in pages[target or name].names)
            expect(f"{name} has a broken link", exists, link)


def main():
    with tempfile.TemporaryDirectory() as folder:
        root = pathlib.Path(folder)
        (root / "source").mkdir()
        for name, text in (("project.cru", PROJECT), ("README.md", README), ("source/main.cru", MAIN), ("source/plants.cru", PLANTS)):
            (root / name).write_text(text, encoding="utf-8")
        code, said = crucio(folder, "doc")
        expect("doc", code == 0 and "wrote" in said, said)
        site = root / "build/documentation"
        check_site(site)
        page = (site / "plants.html").read_text(encoding="utf-8")
        for text in (
            "<p>Everything about plants.\nHeights are in centimeters.</p>", "<em>height</em>", "<strong>negative</strong>",
            '<a href="plants.html#Plant.height"><code>height</code></a>', "<code>a | b</code>",
            '<a href="plants.html#Kind.Tree"><code>Kind.Tree</code></a> or <code>Missing</code>', "<li>First</li>",
            "Second\nwith more text", "<li>inner</li>", '<a href="https://example.org/a_b_c">link</a>', "and another one.",
            '<span class="c"> // A comment</span>', "// Other fields are private.",
            '<a href="plants.html#tallest"><code>tallest</code></a>', "<code>noSuchName()</code>",
            "This is no code &amp; stays &lt;as&gt; it is.", '<li id="Kind.Bush"><code>Bush</code>: A small one.</li>',
            '<section id="Plant.grow" class="member">',
        ):
            expect("plants.html misses", text in page, text)
        for text in ("secret", "hiddenFunction", "hide", "javascript", "<b>"):
            expect("plants.html has", text not in page.partition("<main>")[2], text)
        start = (site / "index.html").read_text(encoding="utf-8")
        for text in ("<title>garden 1.2.0</title>", "Plants &amp; &lt;b&gt;more&lt;/b&gt;", '<a href="plants.html"><code>plants</code></a>',
                     '<a href="plants.html#Plant.grow"><code>plants.Plant.grow</code></a>', "Where the program starts."):
            expect("index.html misses", text in start, text)
        expect("search.js", '["plants.Plant.grow", "plants.html#Plant.grow", "Adds to the height."]' in (site / "search.js").read_text(encoding="utf-8"))

        code, said = crucio(folder, "test")
        expect("test", code == 0 and "2 tests, 0 failed" in said, said)
        lines = PLANTS.splitlines()
        where = f"plants.cru:{lines.index('/// expect(plant.height == 5);') + 1}:5"
        (root / "source/plants.cru").write_text(PLANTS.replace("height == 5", "height == 6"), encoding="utf-8")
        code, said = crucio(folder, "test")
        expect("a sample that is wrong", code == 1 and where in said and "2 tests, 1 failed" in said, said)
        (root / "source/plants.cru").write_text(PLANTS.replace("expect(plant.height == 5)", "missing(plant)"), encoding="utf-8")
        code, said = crucio(folder, "test")
        expect("a sample with an error", code == 1 and f"{where}: error: there is no 'missing'" in said, said)
        code, said = crucio(folder, "build")
        expect("samples are no part of programs", code == 0, said)
        (root / "source/plants.cru").write_text("void broken( {", encoding="utf-8")
        code, said = crucio(folder, "doc")
        expect("doc of a file with errors", code == 1 and "plants.cru:1:" in said, said)

        library = root / "library"
        code, said = crucio(folder, "doc", "--library", "-o", str(library))
        expect("doc --library", code == 0, said)
        check_site(library)
        code, said = crucio(folder, "test", "--library")
        expect("test --library", code == 0 and ", 0 failed" in said, said)
    print("\n".join(problems))
    print(f"{checks} checks, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
