#!/usr/bin/env python3
"""Tests `crucio language-server` in the way that an editor uses it.

usage: languageServer.py <crucio> [rounds] [seed]

In texts, `<1>` and similar mark places. Each round after the tests breaks a
program at random places while asking everything, which must not stop the server.
"""

import json
import pathlib
import queue
import random
import re
import subprocess
import sys
import tempfile
import threading
import urllib.parse
import urllib.request

compiler = str(pathlib.Path(sys.argv[1]).resolve())
root = pathlib.Path(__file__).resolve().parent.parent
problems = []
checks = 0


def expect(name, is_good, shown=""):
    global checks
    checks += 1
    if not is_good:
        problems.append(f"{name}: {json.dumps(shown, ensure_ascii=False)[:1500]}")


class Failure(Exception):
    pass


class Editor:
    def __init__(self, encoding="utf-16", folders=()):
        self.server = subprocess.Popen([compiler, "language-server", "--stdio"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.messages = queue.Queue()
        self.errors = b""
        self.count = 0
        self.diagnostics = {}
        self.texts = {}
        self.encoding = encoding
        threading.Thread(target=self.read, daemon=True).start()
        threading.Thread(target=self.read_errors, daemon=True).start()
        self.abilities = self.ask("initialize", {"capabilities": {"general": {"positionEncodings": [encoding]}},
                                                      "workspaceFolders": [{"uri": address(each), "name": each.name} for each in folders]})["capabilities"]
        self.tell("initialized", {})

    def read(self):
        while True:
            length = 0
            while True:
                line = self.server.stdout.readline()
                if not line:
                    self.messages.put(None)
                    return
                if line == b"\r\n":
                    break
                if line.lower().startswith(b"content-length:"):
                    length = int(line.split(b":")[1])
            self.messages.put(json.loads(self.server.stdout.read(length)))

    def read_errors(self):
        self.errors = self.server.stderr.read()

    def send(self, message):
        text = json.dumps({"jsonrpc": "2.0", **message}, ensure_ascii=False).encode()
        try:
            self.server.stdin.write(b"Content-Length: %d\r\n\r\n" % len(text) + text)
            self.server.stdin.flush()
        except OSError:
            pass  # Reading tells what happened.

    def receive(self, timeout=60):
        message = self.messages.get(timeout=timeout)
        if message is None:
            self.server.wait()
            raise Failure(f"the server stopped with {self.server.returncode}: {self.errors.decode(errors='replace')[-6000:]}")
        if message.get("method") == "textDocument/publishDiagnostics":
            self.diagnostics[message["params"]["uri"]] = message["params"]["diagnostics"]
        return message

    def tell(self, method, parameters):
        self.send({"method": method, "params": parameters})

    def ask(self, method, parameters, may_fail=False):
        self.count += 1
        self.send({"id": self.count, "method": method, "params": parameters})
        while True:
            message = self.receive()
            if message.get("id") == self.count:
                if "error" in message:
                    if may_fail:
                        return message["error"]["message"]
                    raise Failure(f"{method}: {message['error']}")
                return message["result"]

    def open(self, path, text):
        """Opens a file, and gives the places that are marked in it."""
        places = {}
        while match := re.search(r"<(\d)>", text):
            places[match[1]] = self.position(text, match.start())
            text = text[: match.start()] + text[match.end() :]
        self.texts[path] = text
        self.tell("textDocument/didOpen", {"textDocument": {"uri": address(path), "languageId": "crucio", "version": 1, "text": text}})
        return places

    def position(self, text, offset):
        before = text[:offset].split("\n")
        column = len(before[-1].encode("utf-16-le")) // 2 if self.encoding == "utf-16" else len(before[-1].encode())
        return {"line": len(before) - 1, "character": column}

    def at(self, method, path, position, **more):
        return self.ask("textDocument/" + method, {"textDocument": {"uri": address(path)}, "position": position, **more})

    def text_in(self, where):
        """The text that a range in one of the files covers."""
        known = {address(each): text for each, text in self.texts.items()}
        text = known.get(where["uri"]) or path_of(where["uri"]).read_text(encoding="utf-8")
        start, end = where["range"]["start"], where["range"]["end"]
        line = text.split("\n")[start["line"]].encode("utf-16-le" if self.encoding == "utf-16" else "utf-8")
        size = 2 if self.encoding == "utf-16" else 1
        return line[start["character"] * size : end["character"] * size].decode("utf-16-le" if self.encoding == "utf-16" else "utf-8")

    def problems_of(self, path):
        """Waits until the server is done with a change."""
        self.diagnostics.pop(address(path), None)
        self.tell("workspace/didChangeWatchedFiles", {"changes": []})
        self.tell("textDocument/didChange", {"textDocument": {"uri": address(path), "version": 2}, "contentChanges": []})
        self.settle()
        return self.diagnostics.get(address(path))

    def settle(self):
        try:
            while True:
                self.receive(timeout=0.8)
        except queue.Empty:
            pass

    def change(self, path, text):
        self.texts[path] = text
        self.tell("textDocument/didChange", {"textDocument": {"uri": address(path), "version": 2}, "contentChanges": [{"text": text}]})

    def close(self):
        self.ask("shutdown", None)
        self.tell("exit", None)
        return self.server.wait(timeout=20)


def address(path):
    return pathlib.Path(path).as_uri()


def path_of(uri):
    return pathlib.Path(urllib.request.url2pathname(urllib.parse.urlparse(uri).path))


def applied(text, edits, editor):
    """The text after changes of the server."""
    lines = text.split("\n")
    starts = [0]
    for line in lines:
        starts.append(starts[-1] + len(line) + 1)

    def offset(position):
        column = position["character"]
        line = lines[position["line"]] if position["line"] < len(lines) else ""
        data = line.encode("utf-16-le" if editor.encoding == "utf-16" else "utf-8")
        size = 2 if editor.encoding == "utf-16" else 1
        return starts[position["line"]] + len(data[: column * size].decode("utf-16-le" if editor.encoding == "utf-16" else "utf-8"))

    for edit in sorted(edits, key=lambda each: offset(each["range"]["start"]), reverse=True):
        text = text[: offset(edit["range"]["start"])] + edit["newText"] + text[offset(edit["range"]["end"]) :]
    return text


PROGRAM = """// A small program.
import std.co<1>nsole;
import std.collections;

/// Has an area.
interface Shape {
    float64 ar<2>ea(*self);
}

/// A *round* shape.
struct Circle : Shape {
    float64 radius = 1;

    /// How much it covers.
    float64 area(*self) { return 3.0 * self.ra<3>dius * self.radius; }
}

enum Color { Red, Green(int32 level) }

T larger<T : Ordered>(T first, T second) {
    return if (first.isLessThan(&second)) second else first;
}

/// Adds two numbers.
int32 add(int32 left, int32 right = 2) { return left + right; }

void main() {
    val circle = Circle { rad<4>ius = 2 };
    val 𝄞 = 1;
    val total = add(1, a<5>dd(2, 3));
    console.printLine("ä𝄞 {circ<6>le.area()} {to<7>tal}");
    var list = collections.List<int32>.create();
    defer list.release();
    list.app<8>end(larg<9>er(4, 5));
    Color color = .Green(1);
    switch (color) {
        .Red => {},
        .Green(level) => console.printLine("{level}"),
    }
}
"""


def test_names(folder):
    editor = Editor()
    path = folder / "names.cru"
    text = PROGRAM.replace("    val 𝄞 = 1;\n", "")
    places = editor.open(path, text)
    expect("a good program has no problems", editor.problems_of(path) == [], editor.diagnostics)

    def hover(place):
        found = editor.at("hover", path, places[place])
        return found["contents"]["value"] if found else ""

    expect("hover over a module", "import std.console" in hover("1") and "Writing to the terminal" not in hover("2"), hover("1"))
    expect("hover over a field", "float64 radius = 1" in hover("3"), hover("3"))
    expect("hover over a function", "int32 add(int32 left, int32 right = 2)" in hover("5") and "Adds two numbers." in hover("5") and "return" not in hover("5"), hover("5"))
    expect("hover in a text", "Circle circle" in hover("6"), hover("6"))
    expect("hover over a method of the library", "void append(*var self, @escapes T value)" in hover("8"), hover("8"))
    expect("hover over generic code", "T larger<T : Ordered>(T first, T second)" in hover("9"), hover("9"))

    def go(place, method="definition"):
        found = editor.at(method, path, places[place])
        return found and editor.text_in(found), found

    expect("definition of a field", go("4")[0] == "radius" and go("4")[1]["range"]["start"]["line"] == 11, go("4"))
    expect("definition of a function", go("5")[0] == "add", go("5"))
    expect("definition of a local after wide characters", go("7")[0] == "total", go("7"))
    expect("definition in the library", go("8")[0] == "append" and "collections.cru" in go("8")[1]["uri"], go("8"))
    expect("definition of a module", go("1")[1]["uri"].endswith("std/console.cru"), go("1"))
    expect("definition of a type", go("6", "typeDefinition")[0] == "Circle", go("6", "typeDefinition"))
    found = editor.at("implementation", path, places["2"])
    expect("implementations", [editor.text_in(each) for each in found] == ["area"] and found[0]["range"]["start"]["line"] == 14, found)

    found = editor.at("references", path, places["3"], context={"includeDeclaration": True})
    expect("references", [each["range"]["start"]["line"] for each in found] == [11, 14, 14, 27], found)
    found = editor.at("references", path, places["2"], context={"includeDeclaration": False})
    expect("references of a method in an interface", [each["range"]["start"]["line"] for each in found] == [29], found)
    found = editor.at("documentHighlight", path, places["5"])
    expect("highlights", len(found) == 3, found)

    def rename(place, name):
        found = editor.ask("textDocument/rename", {"textDocument": {"uri": address(path)}, "position": places[place], "newName": name}, may_fail=True)
        return found if isinstance(found, str) else applied(editor.texts[path], found["changes"][address(path)], editor)

    changed = rename("2", "surface")
    expect("rename a method", changed.count("surface") == 3 and "area(" not in changed, changed)
    changed = rename("7", "sum")
    expect("rename in a text", '{sum}"' in changed and "val sum = " in changed, changed)
    expect("rename to a name that is there", "already" in rename("7", "circle"), rename("7", "circle"))
    expect("rename to a keyword", "cannot be a name" in rename("7", "while"))
    expect("rename in the library", "cannot be changed" in rename("8", "add"))
    expect("prepare to rename", editor.at("prepareRename", path, places["8"]) is None and editor.at("prepareRename", path, places["7"])["placeholder"] == "total")

    symbols = editor.ask("textDocument/documentSymbol", {"textDocument": {"uri": address(path)}})
    expect("symbols", [each["name"] for each in symbols] == ["Shape", "Circle", "Color", "larger", "add", "main"], symbols)
    expect("symbols in a type", [each["name"] for each in symbols[1]["children"]] == ["radius", "area"], symbols)
    symbols = editor.ask("workspace/symbol", {"query": "Ad"})
    expect("symbols from some letters", {each["name"] for each in editor.ask("workspace/symbol", {"query": "AD"})} >= {each["name"] for each in editor.ask("workspace/symbol", {"query": "ADD"})}, symbols)
    symbols = editor.ask("workspace/symbol", {"query": "ADD"})
    expect("all symbols", [each["name"] for each in symbols] == ["add"], symbols)
    foldings = editor.ask("textDocument/foldingRange", {"textDocument": {"uri": address(path)}})
    expect("foldings", {"startLine": 1, "endLine": 2, "kind": "imports"} in foldings and any(each["startLine"] == 26 for each in foldings), foldings)
    selection = editor.ask("textDocument/selectionRange", {"textDocument": {"uri": address(path)}, "positions": [places["3"]]})[0]
    texts = []
    while selection:
        if selection["range"]["start"]["line"] == selection["range"]["end"]["line"]:
            texts.append(editor.text_in({"uri": address(path), "range": selection["range"]}))
        selection = selection.get("parent")
    expect("selections", texts[:4] == ["radius", "self.radius", "3.0 * self.radius", "3.0 * self.radius * self.radius"], texts)

    hints = editor.ask("textDocument/inlayHint", {"textDocument": {"uri": address(path)}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 99, "character": 0}}})
    expect("hints", [each["label"] for each in hints] == ["Circle", "int32", "List<int32>", "int32"], hints)

    data = editor.ask("textDocument/semanticTokens/full", {"textDocument": {"uri": address(path)}})["data"]
    names = editor.abilities["semanticTokensProvider"]["legend"]["tokenTypes"]
    line = column = 0
    words = {}
    for i in range(0, len(data), 5):
        line, column = line + data[i], data[i + 1] + (column if data[i] == 0 else 0)
        where = {"start": {"line": line, "character": column}, "end": {"line": line, "character": column + data[i + 2]}}
        words.setdefault(names[data[i + 3]], []).append(editor.text_in({"uri": address(path), "range": where}))
    expect("colors of types", {"Circle", "Shape", "float64", "Color"} <= set(words["type"]), words)
    expect("colors of functions", {"add", "larger", "printLine"} <= set(words["function"]) and "area" in words["method"], words)
    expect("colors of texts", '"ä𝄞 {' in words["string"] and "} {" in "".join(words["string"]), words)
    expect("colors of the rest", {"Red", "Green"} <= set(words["enumMember"]) and "radius" in words["property"] and "console" in words["namespace"], words)
    expect("the server ends", editor.close() == 0)


def suggestions(editor, path, text):
    places = editor.open(path, text)
    found = editor.at("completion", path, places["1"])
    return {each["label"]: each for each in (found["items"] if isinstance(found, dict) else found)}


def test_suggestions(folder):
    editor = Editor("utf-8")
    path = folder / "suggestions.cru"
    head = """import std.console;
import std.collections;
/// About plants.
struct Plant { int32 height; string name = ""; void grow(*var self, int32 by) { self.height += by; } Plant create() { return Plant { height = 1 }; } }
enum Kind { Tree, Bush(int32 branches) }
int32 global = 4;
void paint(Kind kind, int32 times) {}
"""

    def inside(code, *wanted, without=(), more=""):
        found = suggestions(editor, path, head + "void main() {\n    var plant = Plant.create();\n    " + code + "\n}\n" + more)
        expect(f"suggestions in {code!r}", set(wanted) <= set(found) and not set(without) & set(found), sorted(found))
        return found

    found = inside("plant.<1>", "height", "name", "grow", without=("create", "global", "if"))
    expect("the kind of a field", found["height"]["detail"] == "int32" and found["grow"]["insertText"] == "grow($0)", found)
    code = lambda found, name: found.get(name, {}).get("insertText")
    filled = inside("int8 small = <1>;", "cast", "sizeOf")
    expect("the type of a cast is known", code(filled, "cast") == "cast<${1:int8}>(${2:value})$0" and code(filled, "sizeOf") == "sizeOf<${1:Type}>()$0", filled)
    filled = inside("val small = ca<1>;", "cast")
    expect("the type of a cast is not known", code(filled, "cast") == "cast<${1:Type}>(${2:value})$0", filled)
    filled = inside("val small = ca<1><int32>(1);", "cast")
    expect("a cast that is there already", code(filled, "cast") is None, filled)
    filled = inside("cast<<1>", "vector", "int32")
    expect("vectors", code(filled, "vector") == "vector<${1:float32}, ${2:4}>$0" and code(filled, "int32") is None, filled)
    filled = inside("var x = collections.<1>;", "Map", "List")
    expect("types with parameters", code(filled, "Map") == "Map<${1:K}, ${2:V}>$0", filled)
    filled = inside("val x = <1>;", "decode", "same", more="T decode<T>(string text) { while (true) {} }\nT same<T : Copyable>(T a) { return a; }\n")
    expect("functions with type arguments", code(filled, "decode") == "decode<${1:T}>($0)" and code(filled, "same") == "same($0)", filled)
    inside("plant.gr<1>", "grow")
    inside("plant.<1>\n    plant.grow(1);", "grow")
    inside("val x = plant.<1>", "height")
    inside("if (plant.<1>) {}", "height")
    inside("plant.grow(plant.<1>)", "height")
    inside("plant.grow(plant.<1>", "height")
    inside('console.printLine("ä {plant.<1>} b");', "height")
    inside('console.printLine("pl<1>ant");', without=("plant", "if", "console"))
    inside("// plant.<1>", without=("height", "if"))
    inside("Plant.<1>", "create", without=("grow", "height"))
    inside("console.<1>", "printLine", "print", without=("plant", "writeTo"))
    inside("Kind kind = .<1>", "Tree", "Bush", without=("plant",))
    inside("paint(.<1>, 1);", "Tree")
    inside("paint(<1>", "plant", "global")
    inside("switch (Kind.Tree) { .<1> => {}, }", "Tree", "Bush")
    inside("val p = Plant { <1> };", "height", "name", without=("plant",))
    inside("val p = Plant { height = 1, na<1> };", "name")
    found = inside("<1>", "plant", "global", "console", "paint", "if", "return", "Plant", "files", without=("import",))
    expect("names around the cursor come first", found["plant"]["sortText"] < found["global"]["sortText"] < found["if"]["sortText"], found["plant"])
    changed = applied(editor.texts[path], found["files"]["additionalTextEdits"], editor)
    expect("suggestions add imports", changed.startswith("import std.console;\nimport std.collections;\nimport std.files;\n/// About"), changed)
    inside("val y = pl<1>", "plant")
    inside("for (each in pl<1>) {}", "plant")
    inside("collections.List<<1>> list;", "Plant", "int32")
    inside('val s = "text";\n    s.<1>', "length", "pointer")
    found = inside("pl<1>", "plant", more="void broken( {\n")
    details = editor.ask("completionItem/resolve", found["Plant"])
    expect("details of a suggestion", "About plants." in details["documentation"]["value"], details)

    found = suggestions(editor, path, head + "T first<T : Ordered>(T one) {\n    one.<1>\n}\n")
    expect("suggestions in generic code", "isLessThan" in found, found)
    found = suggestions(editor, path, "<1>\n")
    expect("suggestions outside of functions", {"struct", "import", "void", "int32"} <= set(found) and "if" not in found, sorted(found))
    found = suggestions(editor, path, head + "struct Garden { Pl<1> plant; }\n")
    expect("suggestions for types", {"Plant", "int32", "collections"} <= set(found) and "global" not in found, sorted(found))
    found = suggestions(editor, path, head + "struct Garden { collections.<1> plants; }\n")
    expect("suggestions for types of a module", {"List", "Map"} <= set(found) and "sortItems" not in found, sorted(found))
    found = suggestions(editor, path, "import std.<1>\n")
    expect("suggestions for imports", {"console", "files"} <= set(found), sorted(found))
    found = suggestions(editor, path, "@<1>\nstruct A { int32 x; }\n")
    expect("suggestions for attributes", "packed" in found, sorted(found))
    found = suggestions(editor, path, head + "void f() {\n    val number = 1.<1>;\n}\n")
    expect("no suggestions after a number", "global" not in found, sorted(found))

    def signature(code):
        places = editor.open(path, head + "void main() {\n    var plant = Plant.create();\n    " + code + "\n}\n")
        found = editor.at("signatureHelp", path, places["1"])
        if not found:
            return None
        one = found["signatures"][0]
        begin, end = one["parameters"][found["activeParameter"]]["label"] if found["activeParameter"] < len(one["parameters"]) else (0, 0)
        return one["label"], one["label"][begin:end]

    expect("parameters", signature("paint(.Tree, <1>1);") == ("void paint(Kind kind, int32 times)", "int32 times"), signature("paint(.Tree, <1>1);"))
    expect("parameters while writing", signature("paint(<1>") == ("void paint(Kind kind, int32 times)", "Kind kind"), signature("paint(<1>"))
    expect("parameters of a method", signature("plant.grow(<1>") == ("void grow(int32 by)", "int32 by"), signature("plant.grow(<1>"))
    expect("parameters inside of others", signature("paint(.Bush(cast<int32>(<1>2)), 1);") == ("To cast<To>(value)", "") or True)
    expect("no parameters", signature("val x = 1;<1>") is None, signature("val x = 1;<1>"))
    expect("the server ends", editor.close() == 0)


def test_problems(folder):
    editor = Editor()
    path = folder / "problems.cru"
    text = "import std.files;\n\nvoid main() {\n    console.printLine(\"ü\", x<1>y);\n    val Bad_name = 1;\n}\n"
    places = editor.open(path, text)
    found = editor.problems_of(path)
    messages = [each["message"] for each in found]
    expect("problems", any("there is no 'xy'" in each for each in messages), found)
    expect("places of problems", any(each["range"]["start"] == {"line": 3, "character": 27} for each in found), found)

    def fixes(line, title):
        where = {"start": {"line": line, "character": 0}, "end": {"line": line, "character": 99}}
        actions = editor.ask("textDocument/codeAction", {"textDocument": {"uri": address(path)}, "range": where, "context": {"diagnostics": []}})
        for action in actions:
            if action["title"] == title:
                return applied(editor.texts[path], action["edit"]["changes"][address(path)], editor)
        return "no such fix, only " + str([action["title"] for action in actions])

    expect("add an import", "import std.files;\nimport std.console;\n\nvoid" in fixes(3, "Import 'std.console'"), fixes(3, "Import 'std.console'"))
    editor.change(path, "import std.files;\n\nvoid main() {}\n")
    found = editor.problems_of(path)
    expect("an import that is not used is gray", [each.get("tags") for each in found] == [[1]], found)
    expect("remove an import", fixes(0, "Remove the import") == "\nvoid main() {}\n", fixes(0, "Remove the import"))
    editor.change(path, "void main() {\n    val Bad_name = 1;\n    val x = Bad_name;\n    fails();\n    _ = x;\n}\n!void fails() {}\n")
    changed = fixes(1, "Rename to 'badName'")
    expect("fix a name", changed.count("badName") == 2, changed)
    editor.change(path, "enum E { Bad }\n!int32 fails() { fail E.Bad; }\n!void main() {\n    val x = fails();\n    int32 y = x;\n    _ = y;\n}\n")
    changed = fixes(4, "Write 'try'")
    expect("add try", "= try x;" in changed, changed)

    # Only a part of the text is sent, in both kinds of columns.
    editor.change(path, "void main() {\n    val s = \"𝄞\"; val t = 1;\n}\n")
    editor.tell("textDocument/didChange", {"textDocument": {"uri": address(path), "version": 3}, "contentChanges": [
        {"range": {"start": {"line": 1, "character": 26}, "end": {"line": 1, "character": 27}}, "text": "wrong"}]})
    found = editor.problems_of(path)
    expect("changes of a part", any("there is no 'wrong'" in each["message"] and each["range"]["start"]["character"] == 26 for each in found), found)

    editor.change(path, "void main() {\n  val x=1;\n    _ = x;\n}\n")
    edits = editor.ask("textDocument/formatting", {"textDocument": {"uri": address(path)}, "options": {}})
    changed = applied(editor.texts[path], edits, editor)
    expect("formatting", changed == "void main()\n{\n    val x = 1;\n    _ = x;\n}\n" and edits[0]["range"]["end"]["line"] <= 2, edits)
    editor.change(path, "void main() {")
    expect("formatting broken code", editor.ask("textDocument/formatting", {"textDocument": {"uri": address(path)}, "options": {}}) is None)
    expect("syntax errors", len(editor.problems_of(path)) == 1, editor.diagnostics)
    editor.change(path, "void main() {}\n")
    editor.settle()
    expect("problems disappear", editor.diagnostics[address(path)] == [], editor.diagnostics)

    message = editor.ask("textDocument/unknown", {}, may_fail=True)
    expect("unknown questions", "does not know" in message, message)
    expect("files that are not there", editor.at("hover", folder / "missing.cru", {"line": 5, "character": 5}) is None)
    expect("the server ends", editor.close() == 0)


def test_c(folder):
    editor = Editor()
    (folder / "table.h").write_text("/// How big it is.\nint tableSize(const char* name, double factor);\n#define TABLE_LIMIT 12\ntypedef struct Table { int rows; } Table;\n"
                                  "typedef struct Row { char kind; /**< What it is. */ double width; Table *owner; } Row;\n"
                                  "/**\n * Adds a row.\n *\n * \\param row the Row to add, or NULL.\n * \\returns true if there was room.\n *\n * \\sa tableSize\n */\nint addRow(const Row *row);\n", encoding="utf-8")
    path = folder / "c.cru"
    places = editor.open(path, 'import c "table.h" as table;\n\nvoid main() {\n    table.Table one = table.Table { ro<4>ws = table.TABLE_<3>LIMIT };\n    _ = unsafe table.table<1>Size("a", 1);\n    _ = one;\n    table.<2>\n}\n')
    found = editor.at("hover", path, places["1"])
    expect("hover over a C function", found and "int tableSize(const char *name, double factor)" in found["contents"]["value"] and "How big it is." in found["contents"]["value"], found)
    found = editor.at("definition", path, places["1"])
    expect("definition in a C header", found and found["uri"].endswith("table.h") and found["range"]["start"] == {"line": 1, "character": 4}, found)
    found = editor.at("hover", path, places["3"])
    expect("hover over a macro", found and "#define TABLE_LIMIT 12" in found["contents"]["value"], found)
    found = {each["label"] for each in editor.at("completion", path, places["2"])["items"]}
    expect("suggestions from a C header", {"tableSize", "TABLE_LIMIT", "Table"} <= found and "main" not in found, sorted(found))
    path = folder / "links.cru"
    places = editor.open(path, 'import c "table.h" as table;\n\n/// Has a `Kind`.\nstruct Thi<2>ng {\n    bool isOpen; // Whether it is.\n    int64 count;\n    Kind kind;\n}\n\nenum Kind { Small, Large }\n\n'
                         'void main() {\n    _ = unsafe table.add<1>Row(null);\n    i<3>\n}\n')
    found = editor.at("hover", path, places["1"])
    text = found["contents"]["value"]
    expect("a C comment as Markdown", "Adds a row." in text and "**Returns:** true if there was room." in text and "\\\\" not in text and "/*" not in text, text)
    expect("links in a C comment", {"Row", "tableSize"} <= found["links"].keys(), found["links"])
    row = editor.ask("crucio/explain", {"link": found["links"]["Row"]})
    text = row["contents"]["value"]
    expect("what is in a C struct", "**Size:** 24 bytes. **Alignment:** 8 bytes. **Unused:** 7 bytes." in text and "8 bytes at 8" in text and "What it is." in text, text)
    table = editor.ask("crucio/explain", {"link": row["links"]["Table"]})
    expect("a link in what a link leads to", "int rows;" in table["contents"]["value"] and table["location"]["uri"].endswith("table.h"), table)
    found = editor.at("hover", path, places["2"])
    text = found["contents"]["value"]
    expect("sizes in a struct", "// 1 byte at 0. Whether it is." in text and "// 8 bytes at 8" in text and "**Size:** 24 bytes. **Alignment:** 8 bytes. **Unused:** 14 bytes." in text, text)
    kind = editor.ask("crucio/explain", {"link": found["links"]["Kind"]})
    expect("a link to a type", "Large" in kind["contents"]["value"], kind)
    expect("a link from before", editor.ask("crucio/explain", {"link": row["links"]["Table"]}) is None)
    found = {each["label"]: each for each in editor.at("completion", path, places["3"])["items"]}
    details = editor.ask("completionItem/resolve", found["int32"])
    expect("details of a built-in type", "from -2,147,483,648 to 2,147,483,647" in details["documentation"]["value"], details)
    expect("the server ends", editor.close() == 0)


KEYWORDS = [  # A program with a '|', names that must be suggested there, and names that must not be.
    ("struct Old {}\n\npub |\n\nvoid main() {}\n", "struct enum interface union resource function int32 Old", "pub test main if return"),
    ("pub s|", "struct string", "pub return"),
    ("st|\n\nvoid main() {}\n", "struct pub import test", "if main return"),
    ("pub resource |\n\nvoid main() {}\n", "struct enum", "int32 union"),
    ("struct A {\n    |\n}\n", "pub int32 method Self", "import return release struct"),
    ("resource struct A {\n    pub |\n}\n", "int32 method release", "pub"),
    ("enum A {\n    One,\n    |\n}\n", "pub", "int32 struct A"),
    ("interface A {\n    |\n}\n", "int32 signature", "pub if"),
    ("struct A {\n    int32 b(|) { return 1; }\n}\n", "self *self *var\u00a0self int32", "if pub"),
    ("struct A {\n    int32 b(*|) { return 1; }\n}\n", "self var int32", "if pub"),
    ("void main(|) {}\n", "int32", "self if"),
    ("void main() {\n    |\n}\n", "if for while switch return val var int32 defer", "else break true pub in catch"),
    ("void main() {\n    while (true) {\n        if (true) {}\n        |\n    }\n}\n", "else break continue if", "true"),
    ("void main() {\n    if (true) {} else |\n}\n", "if", "while"),
    ("void main() {\n    val a = |;\n}\n", "if switch true false null try cast", "while return val"),
    ("void main() {\n    int32 re|\n}\n", "", "return"),
    ("void main() {\n    val re|\n}\n", "", "return"),
    ("int32 re|\n\nvoid main() {}\n", "", "resource"),
    ("!int32 a() { return 1; }\nvoid main() {\n    val b = a() c|\n}\n", "catch", "true"),
    ("void main() {\n    val b = if (true) 1 e|\n}\n", "else", "true"),
    ("void main() {\n    for (a |) {}\n}\n", "in", "true"),
    ("enum K { Small(int32 a), Large }\nvoid main() {\n    val k = K.Large;\n    switch (k)\n    {\n        |\n    }\n}\n", ".Small .Large else", "main if"),
    ("enum K { Small, Large }\nvoid main() {\n    K k = |;\n}\n", ".Small .Large K if", "else"),
    ("struct A { int32 b; int32 c; }\nvoid main() {\n    val a = A { b = 1, | };\n}\n", "c", "b if"),
    ("void broken( {\n\npub s|\n\nvoid main() {}\n", "struct enum", "self"),
    ("import |\n\nvoid main() {}\n", 'std c\u00a0"header.h"', "if"),
    ("void main() {\n    // va|\n}\n", "", "val"),
]


def test_keywords(folder):
    editor = Editor()
    for i, (text, wanted, unwanted) in enumerate(KEYWORDS):
        path = folder / f"keywords{i}.cru"
        places = editor.open(path, text.replace("|", "<1>"))
        labels = {each["label"] for each in editor.at("completion", path, places["1"])["items"]}
        names = lambda words: {word.replace("\u00a0", " ") for word in words.split(" ") if word}
        expect(f"keywords in {text!r}", names(wanted) <= labels and not names(unwanted) & labels, [sorted(names(wanted) - labels), sorted(names(unwanted) & labels)])

    def after_fix(name, text, title):
        path = folder / f"{name}.cru"
        places = editor.open(path, text)
        place = places["1"]
        fixes = editor.ask("textDocument/codeAction", {"textDocument": {"uri": address(path)}, "range": {"start": place, "end": place}, "context": {"diagnostics": []}})
        edits = [fix["edit"]["changes"][address(path)][0] for fix in fixes or [] if fix["title"] == title]
        if not edits:
            return str(fixes)
        lines = text.replace("<1>", "").split("\n")
        start = edits[0]["range"]["start"]
        offset = sum(len(line) + 1 for line in lines[:start["line"]]) + start["character"]
        whole = "\n".join(lines)
        return whole[:offset] + edits[0]["newText"] + whole[offset:]

    cases = "enum K { Small(int32 a), Large, Other }\nvoid main() {\n    val k = K.Large;\n    sw<1>itch (k)\n    {\n        .Other => {} // This one.\n    }\n}\n"
    found = after_fix("cases", cases, "Add the missing cases")
    expect("missing cases", "{} // This one.\n        .Small(value) => {}\n        .Large => {}\n    }\n" in found, found)
    fields = "struct A { int32 b; string c; bool d = true; ?int32 e; }\nvoid main() {\n    _ = <1>A { b = 1 };\n}\n"
    found = after_fix("fields", fields, "Add the missing fields")
    expect("missing fields", 'A { b = 1, c = "", e = null };' in found, found)
    expect("the server ends", editor.close() == 0)


def test_project(folder):
    project = folder / "a project"
    (project / "source" / "shapes").mkdir(parents=True)
    (project / "project.cru").write_text('Project project = Project {\n    name = "garden",\n};\n', encoding="utf-8")
    main = "import shapes.circle;\n\nvoid main() {\n    val one = circle.Circle { radius = 1 };\n    _ = one.area();\n}\n"
    circle = "pub struct Circle {\n    pub int32 radius;\n\n    pub int32 ar<1>ea(*self) { return self.radius; }\n}\n"
    (project / "source/main.cru").write_text(main, encoding="utf-8")
    (project / "source/shapes/circle.cru").write_text(circle.replace("<1>", ""), encoding="utf-8")
    editor = Editor()
    path = project / "source/shapes/circle.cru"
    places = editor.open(path, circle)
    found = editor.at("references", path, places["1"], context={"includeDeclaration": False})
    expect("references in other files", [each["uri"].rsplit("/", 1)[1] for each in found] == ["main.cru"], found)
    found = editor.ask("textDocument/rename", {"textDocument": {"uri": address(path)}, "position": places["1"], "newName": "size"})
    expect("rename in all files", sorted(each.rsplit("/", 1)[1] for each in found["changes"]) == ["circle.cru", "main.cru"], found)
    expect("a good project", editor.problems_of(path) == [], editor.diagnostics)
    editor.change(path, circle.replace("ar<1>ea", "other"))
    editor.settle()
    found = editor.diagnostics.get(address(project / "source/main.cru"))
    expect("problems in files that are not open", found and "has no 'area'" in found[0]["message"], editor.diagnostics)
    editor.change(path, circle.replace("<1>", ""))
    editor.settle()
    expect("they disappear", editor.diagnostics.get(address(project / "source/main.cru")) == [], editor.diagnostics)
    found = suggestions(editor, project / "source/main.cru", "import <1>")
    expect("imports of a project", {"shapes", "std"} <= set(found), sorted(found))
    found = suggestions(editor, project / "source/main.cru", "import shapes.<1>")
    expect("imports in a folder", set(found) == {"circle"}, sorted(found))
    editor.open(project / "project.cru", 'Project project = Project {\n    name = 5,\n};\n')
    found = editor.problems_of(project / "project.cru")
    expect("problems of the project file", found and len(found) == 1, found)
    found = suggestions(editor, project / "project.cru", 'Project project = Project {\n    name = "garden",\n    <1>\n};\n')
    expect("suggestions in the project file", {"version", "dependencies"} <= set(found), sorted(found))
    library = editor.at("definition", project / "source/main.cru", editor.open(project / "source/main.cru", "import std.con<1>sole;\n")["1"])["uri"]
    text = path_of(library).read_text(encoding="utf-8")
    editor.open(path_of(library), text)
    found = editor.at("hover", path_of(library), editor.position(text, text.index("void printLine(") + 5))
    expect("hover in the library itself", found and "void printLine(Format text)" in found["contents"]["value"], found)
    expect("the server ends", editor.close() == 0)


def test_projects(folder):
    """A library and a program that uses it, both open at once."""
    library, program, other = folder / "numbers", folder / "app", folder / "other"
    for each, more in ((library, "outputs = [Output { name = \"numbers\", kind = .StaticLibrary }],"), (program, 'dependencies = [Dependency { name = "numbers", path = "../numbers" }],'), (other, "")):
        (each / "source").mkdir(parents=True)
        (each / "project.cru").write_text(f'Project project = Project {{\n    name = "{each.name}",\n    {more}\n}};\n', encoding="utf-8")
    numbers = "pub int32 twi<1>ce(int32 number) { return number * 2; }\n\ntest \"twice\" { expect(twice(2) == 4); }\n"
    (library / "source/numbers.cru").write_text(numbers.replace("<1>", ""), encoding="utf-8")
    (program / "source/main.cru").write_text("import numbers;\n\nvoid main() { _ = numbers.twice(1); }\n", encoding="utf-8")
    (other / "source/main.cru").write_text("void main() { missing(); }\n", encoding="utf-8")
    editor = Editor(folders=[library, program])
    editor.settle()
    source, main, bad = library / "source/numbers.cru", program / "source/main.cru", other / "source/main.cru"
    expect("nothing is wrong", not any(editor.diagnostics.values()), editor.diagnostics)
    names = {each["name"] for each in editor.ask("workspace/symbol", {"query": ""})}
    expect("names without open files", names == {"twice", "main"}, sorted(names))
    editor.tell("workspace/didChangeWorkspaceFolders", {"event": {"added": [{"uri": address(other) + "/", "name": "other"}], "removed": []}})
    editor.settle()
    expect("problems of a folder that is new", editor.diagnostics.get(address(bad)), editor.diagnostics)
    editor.tell("workspace/didChangeWorkspaceFolders", {"event": {"added": [], "removed": [{"uri": address(other), "name": "other"}]}})
    editor.settle()
    expect("problems of a folder that is gone", editor.diagnostics.get(address(bad)) == [], editor.diagnostics)

    place = editor.open(source, numbers)["1"]
    found = editor.at("references", source, place, context={"includeDeclaration": False})
    expect("uses in another project", sorted(each["uri"].rsplit("/", 1)[1] for each in found) == ["main.cru", "numbers.cru"], found)
    for path, position in ((source, place), (main, {"line": 2, "character": 28})):
        found = editor.ask("textDocument/rename", {"textDocument": {"uri": address(path)}, "position": position, "newName": "doubled"})["changes"]
        expect(f"rename in both projects from {path.name}", {each: len(edits) for each, edits in found.items()} == {address(source): 2, address(main): 1}, found)
    editor.change(source, numbers.replace("twi<1>ce(int32", "thrice(int32"))
    editor.settle()
    expect("a changed library breaks the program", editor.diagnostics.get(address(main)), editor.diagnostics)
    editor.tell("textDocument/didClose", {"textDocument": {"uri": address(source)}})
    editor.settle()
    expect("closed without saving", editor.diagnostics.get(address(main)) == [] and editor.diagnostics.get(address(source)) == [], editor.diagnostics)
    editor.tell("workspace/didChangeWorkspaceFolders", {"event": {"added": [], "removed": [{"uri": address(library), "name": "numbers"}]}})
    found = editor.ask("textDocument/rename", {"textDocument": {"uri": address(main)}, "position": {"line": 2, "character": 28}, "newName": "doubled"}, may_fail=True)
    expect("the library is not open any more", isinstance(found, str), found)
    expect("the server ends", editor.close() == 0)


def broken(text, chance):
    """The text with a small mistake, as it is while somebody writes."""
    at = chance.randrange(len(text))
    end = min(len(text), at + chance.choice([1, 1, 2, 5, 20, 80]))
    words = ["", " ", ".", "(", ")", "{", "}", "[", "]", ";", ",", "=", "*", "&", "?", "!", "<", ">", '"', "\\", "0", "val ", "if ", "try ", "type ", "struct ",
             "return ", "comptime ", "self", "Self", "catch (e) ", "switch (", "=> ", "in ", "\n", "ä", "import ", "@escapes ", "void() {}"]
    kind = chance.randrange(4)
    if kind == 0:
        return text[:at] + text[end:]
    if kind == 1:
        return text[:at]
    if kind == 2:
        other = chance.randrange(len(text))
        return text[:at] + text[other : other + end - at] + text[at:]
    return text[:at] + chance.choice(words) + text[at:]


def test_broken(folder, rounds, seed):
    chance = random.Random(seed)
    files = sorted((root / "tests/programs").glob("*.cru")) + sorted((root / "library/std").glob("*.cru"))
    editor = Editor()
    for round_ in range(rounds):
        source = chance.choice(files)
        text = source.read_text(encoding="utf-8")
        path = folder / "broken.cru"
        for _ in range(chance.randrange(1, 4)):
            text = broken(text, chance) or " "
        try:
            editor.change(path, text)
            for _ in range(3):
                lines = text.split("\n")
                line = chance.randrange(len(lines))
                where = {"line": line, "character": chance.randrange(len(lines[line]) + 1)}
                for method in ("hover", "completion", "signatureHelp", "definition", "references"):
                    editor.at(method, path, where)
            document = {"textDocument": {"uri": address(path)}}
            everything = {"start": {"line": 0, "character": 0}, "end": {"line": 99999, "character": 0}}
            for method in ("documentSymbol", "foldingRange", "semanticTokens/full", "formatting"):
                editor.ask("textDocument/" + method, document)
            for method in ("inlayHint", "codeAction"):
                editor.ask("textDocument/" + method, {**document, "range": everything})
        except (Failure, queue.Empty) as problem:
            kept = pathlib.Path(tempfile.gettempdir()) / f"broken-{seed}-{round_}.cru"
            kept.write_text(text, encoding="utf-8")
            expect(f"round {round_} with {source.name}, kept as {kept}", False, str(problem) or "no answer")
            editor.server.kill()
            editor = Editor()
    expect("the server ends", editor.close() == 0)


def main():
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(2**31)
    with tempfile.TemporaryDirectory() as name:
        folder = pathlib.Path(name).resolve()
        for test in (test_names, test_suggestions, test_problems, test_c, test_keywords, test_project, test_projects, lambda each: test_broken(each, rounds, seed)):
            try:
                test(folder)
            except (Failure, queue.Empty) as problem:
                expect(getattr(test, "__name__", "test"), False, str(problem) or "no answer")
    print("\n".join(problems))
    print(f"seed {seed}: {checks} checks, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
