#!/usr/bin/env python3
"""Checks that the rules for pointers let no pointer outlive its variable.

Makes random functions that pass pointers around without `unsafe`, and runs
those that the compiler accepts while compiling. The interpreter notices every
use of a variable that is gone.

usage: scopes.py <compiler> [programs] [seed]
"""

import concurrent.futures
import os
import pathlib
import random
import re
import subprocess
import sys
import tempfile

compiler = str(pathlib.Path(sys.argv[1]).resolve())
count = int(sys.argv[2]) if len(sys.argv) > 2 else 200
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)

START = """
struct H : Formattable {
    P a;
    P b;
    void format(*self, *var TextWriter writer, FormatOptions options) { writer.writeText(if (*self.a == *self.b) "a" else "b"); }
}
struct Counter : TextWriter {
    int32 total = 0;
    void writeText(*var self, string text) { for (c in text) { self.total +%= cast<uint8>(c); } }
}
int32 read(Format text) { var counter = Counter {}; text.writeTo(&var counter); return counter.total; }
struct K { @escapes P a; P b; }
struct V { int32 own; P a; }
struct D { *var P p; *var H h; }
enum E { One(P p), Two(H h), None }
type P = *int32;
type Get = capturing P();
type Give = capturing void(P);
type Swap = capturing P(*var P);
struct F { Get get; Give give; }
int32 fixed = 7;
var P globalPointer = &fixed;
"""
TYPES = ["int32", "P", "H", "K", "E", "?P", "[2]P", "*var P", "*var H", "*var K", "*var E", "*P", "*H", "[]P", "[]var P", "D", "V", "*V", "*var V", "*var *var P", "Format", "Get", "Give", "Swap", "F", "*var Get"] + ["P", "*var P", "*var P", "*var H"] * 2
CALLS = {"Get": ("P", []), "Give": ("void", ["P"]), "Swap": ("P", ["*var P"])}


class Maker:
    def __init__(self, chooser, functions):
        self.random = chooser
        self.functions = functions  # name, result, parameters
        self.scope = []             # name, type, whether it can change
        self.names = 0
        self.inlines = 0            # how many inline functions are around
        self.favorite = None        # what pointers often point to

    def name(self):
        self.names += 1
        return f"v{self.names}"

    def places(self, mutable):
        """Expressions with an address, and their types."""
        found = []
        for name, kind, can_change in self.scope:
            self.parts(name, kind, can_change, found, 0)
        return [(code, kind) for code, kind, can_change in found if can_change or not mutable]

    def parts(self, code, kind, can_change, found, depth):
        found.append((code, kind, can_change))
        if depth > 2:
            return
        if kind in ("H", "K"):
            for field in "ab":
                self.parts(f"{code}.{field}", "P", can_change, found, depth + 1)
        elif kind == "V":
            found.append((f"{code}.own", "int32", can_change))
            self.parts(f"{code}.a", "P", can_change, found, depth + 1)
        elif kind == "F":
            self.parts(f"{code}.get", "Get", can_change, found, depth + 1)
            self.parts(f"{code}.give", "Give", can_change, found, depth + 1)
        elif kind == "D":
            self.parts(f"{code}.p", "*var P", can_change, found, depth + 1)
            self.parts(f"{code}.h", "*var H", can_change, found, depth + 1)
        elif kind == "[2]P" or kind.startswith("[]"):
            self.parts(f"{code}[{self.random.randrange(2)}]", "P", can_change if kind == "[2]P" else kind == "[]var P", found, depth + 1)
        elif kind == "P":
            found.append((f"(*{code})", "int32", False))
        elif kind.startswith("*var "):
            self.parts(f"(*{code})", kind[5:], True, found, depth + 1)
        elif kind.startswith("*"):
            self.parts(f"(*{code})", kind[1:], False, found, depth + 1)

    def value(self, kind, depth=0):
        """An expression of a type, or None."""
        pick = self.random
        ways = ["place"] * 4 + ["new"] * 3 + ["call"] * 2 + ["if"]
        if depth > 3:
            ways = ["place", "new"]
        for _ in range(6):
            way = pick.choice(ways)
            if way == "place":
                found = [code for code, each in self.places(False) if each == kind]
                if found:
                    return pick.choice(found)
            elif way == "call":
                capturing = [f for f in self.capturing() if f[1] == kind]
                found = capturing if capturing and pick.random() < 0.5 else [f for f in self.functions if f[1] == kind]
                if found:
                    name, _, parameters = pick.choice(found)
                    items = [self.value(each.removeprefix("@escapes "), depth + 1) for each in parameters]
                    if None not in items:
                        return f"{name}({', '.join(items)})"
            elif way == "if":
                first, second = self.value(kind, depth + 1), self.value(kind, depth + 1)
                if first and second:
                    return f"(if ({self.condition()}) {first} else {second})"
            else:
                made = self.new(kind, depth)
                if made:
                    return made
        return None

    def capturing(self):
        """The functions in variables."""
        return [(code, *CALLS[kind]) for code, kind in self.places(False) if kind in CALLS]

    def inline(self, kind, depth):
        """An inline function, which may use everything around it."""
        result, parameters = CALLS[kind]
        size = len(self.scope)
        names = [self.name() for _ in parameters]
        self.scope += [(name, each, False) for name, each in zip(names, parameters)]
        self.inlines += 1
        lines = [self.statement(9, result, ["assign", "assign", "declare", "call", "use"]) for _ in range(self.random.randrange(3))]
        if result != "void":
            value = self.value(result, depth + 2)
            lines.append(f"return {value};" if value else None)
        self.inlines -= 1
        del self.scope[size:]
        if None in lines:
            return None
        given = ", ".join(f"{each} {name}" for name, each in zip(names, parameters))
        return f"{result}({given}) {{ {' '.join(lines)} }}"

    def condition(self):
        return f"(sum +% {self.random.randrange(3)}) % {self.random.choice([2, 3])} == {self.random.randrange(2)}"

    def new(self, kind, depth):
        pick = self.random
        if kind == "int32":
            return str(pick.randrange(3))
        if kind == "Format":
            values = [self.value(pick.choice(["int32", "H", "H", "Format"]), depth + 2) for _ in range(pick.randrange(3))]
            # Quotes cannot stand in braces.
            return '"' + " ".join(f"{{{value}}}" for value in values if value and '"' not in value) + '"'
        if kind in CALLS:
            return self.inline(kind, depth) if depth < 4 and self.inlines < 2 else None
        if kind == "P" and pick.random() < 0.1:
            return "&fixed"
        if kind == "P" and self.favorite and pick.random() < 0.6:
            return self.favorite
        if kind.startswith("*"):
            mutable = kind.startswith("*var ")
            target = "int32" if kind == "P" else kind[5:] if mutable else kind[1:]
            found = [code for code, each in self.places(mutable) if each == target]
            return f"&{'var ' if mutable else ''}{pick.choice(found)}" if found else None
        if kind == "P":
            found = [code for code, each in self.places(False) if each == "int32"]
            return f"&{pick.choice(found)}" if found else "&fixed"
        if kind.startswith("[]"):
            mutable = kind == "[]var P"
            found = [code for code, each in self.places(mutable) if each == "[2]P"]
            return (f"(&var {pick.choice(found)}[..])" if mutable else f"{pick.choice(found)}[..]") if found else None
        items = {"H": ["P", "P"], "K": ["P", "P"], "V": ["P"], "D": ["*var P", "*var H"], "F": ["Get", "Give"], "[2]P": ["P", "P"], "?P": ["P"], "E": [pick.choice(["P", "H"])]}[kind]
        if kind in ("?P", "E") and pick.random() < 0.2:
            return "null" if kind == "?P" else "E.None"
        values = [self.value(each, depth + 1) for each in items]
        if None in values:
            return None
        if kind in ("H", "K"):
            return f"{kind} {{ a = {values[0]}, b = {values[1]} }}"
        if kind == "V":
            return f"V {{ own = 3, a = {values[0]} }}"
        if kind == "D":
            return f"D {{ p = {values[0]}, h = {values[1]} }}"
        if kind == "F":
            return f"F {{ get = {values[0]}, give = {values[1]} }}"
        if kind == "[2]P":
            return f"[{values[0]}, {values[1]}]"
        if kind == "E":
            return f"E.{'One' if items == ['P'] else 'Two'}({values[0]})"
        return values[0]

    def block(self, depth, result):
        size = len(self.scope)
        lines = []
        for _ in range(self.random.randrange(1, 6)):
            tries = (self.statement(depth, result) for _ in range(5))
            lines.append(next((line for line in tries if line), ""))
        lines.append(self.use())
        del self.scope[size:]
        lines.append(self.use())
        return "{ " + " ".join(lines) + " }"

    def use(self):
        """Reads numbers through many of the pointers."""
        found = [code for code, kind in self.places(False) if kind == "int32" and "*" in code]
        found = self.random.sample(found, min(len(found), 8))
        found += [f"*{code}()" for code, kind in self.places(False) if kind == "Get"][-4:]
        found += [f"read({code})" for code, kind in self.places(False) if kind == "Format"][-2:]
        return " ".join(f"sum +%= {code};" for code in found)

    def statement(self, depth, result, ways=None):
        pick = self.random
        way = pick.choice(ways or ["declare"] * 4 + ["assign"] * 5 + ["use"] * 3 + ["block"] * 2 + ["loop", "if", "switch", "each", "return"] + ["call"] * 3)
        if way == "declare" or (depth > 2 and way in ("block", "loop", "if", "switch", "each")):
            kind = pick.choice(TYPES[1:] if ways else TYPES + ["int32"] * 6)
            value = self.value(kind)
            if value is None:
                return ""
            name = self.name()
            self.scope.append((name, kind, True))
            return f"var {kind} {name} = {value};"
        if way == "assign":
            found = [each for each in self.places(True) if each[1] != "int32"]
            if not found:
                return ""
            place, kind = pick.choice(found)
            # Mixing two variables up is more interesting.
            for _ in range(4):
                value = self.value(kind)
                if value and re.findall(r"v\d+", value)[:1] != re.findall(r"v\d+", place)[:1]:
                    break
            return f"{place} = {value};" if value and value != place else ""
        if way == "use":
            found = [code for code, kind in self.places(False) if kind == "int32"]
            return f"sum +%= {pick.choice(found)};" if found else ""
        if way == "block":
            return self.block(depth + 1, result)
        if way == "loop":
            return f"for ({self.name()} in 0..2) {self.block(depth + 1, result)}"
        if way == "if":
            return f"if ({self.condition()}) {self.block(depth + 1, result)} else {self.block(depth + 1, result)}"
        if way == "return":
            value = self.value(result)
            return f"if ({self.condition()}) {{ return {value}; }}" if value else ""
        known = self.functions + self.capturing() * 2
        if way == "call" and known:
            changing = [f for f in known if any("var " in kind for kind in f[2]) or f[1] == "void"]
            name, outcome, parameters = pick.choice(changing if changing and pick.random() < 0.8 else known)
            items = [self.value(each.removeprefix("@escapes "), pick.choice([1, 4])) for each in parameters]
            return "" if None in items else f"{'' if outcome == 'void' else '_ = '}{name}({', '.join(items)});"
        if way == "each":
            mutable = pick.random() < 0.5
            found = [code for code, kind in self.places(mutable) if kind == "[2]P"]
            if not found:
                return ""
            name = self.name()
            self.scope.append((name, "*var P" if mutable else "*P", False))
            body = self.block(depth + 1, result)
            self.scope.pop()
            return f"for (*{'var ' if mutable else ''}{name} in &{'var ' if mutable else ''}{pick.choice(found)}) {body}"
        if way == "switch":
            mutable = pick.random() < 0.5
            found = [code for code, kind in self.places(mutable) if kind == "E"]
            if not found:
                return ""
            first, second = self.name(), self.name()
            mark = pick.choice(["", "*var " if mutable else "*"])
            self.scope.append((first, mark + "P" if mark else "P", False))
            one = self.block(depth + 1, result)
            self.scope[-1] = (second, mark + "H" if mark else "H", False)
            two = self.block(depth + 1, result)
            self.scope.pop()
            return f"switch ({pick.choice(found)}) {{ .One({mark}{first}) => {one} .Two({mark}{second}) => {two} .None => {{}} }}"
        return ""

    def store(self, ways, result):
        tries = (self.statement(9, result, ways) for _ in range(9))
        return next((line for line in tries if line), "")

    def nested(self, result):
        """Variables in two blocks, and calls that may mix them up."""
        outer = ["var int32 o = 1;"]
        self.scope.append(("o", "int32", True))
        outer += [self.store(["declare"], result) for _ in range(self.random.randrange(2, 5))]
        size = len(self.scope)
        inner = ["var int32 i = 2;"]
        self.scope.append(("i", "int32", True))
        self.favorite = "&i"
        if self.random.random() < 0.4:
            kind, code = self.random.choice([("Get", "P() { return &i; }"), ("Swap", "P(*var P r) { val was = *r; *r = if (sum % 2 == 0) was else &i; return was; }"),
                                             ("Give", "void(P r) { sum +%= *r + i; }")])
            name = self.name()
            inner.append(f"var {kind} {name} = {code};")
            self.scope.append((name, kind, True))
        inner += [self.store(["declare"], result) for _ in range(self.random.randrange(1, 4))]
        inner += [self.store(["call", "call", "assign"], result) for _ in range(self.random.randrange(2, 9))]
        del self.scope[size:]
        self.favorite = None
        return "\n".join(outer + ["{"] + inner + ["}", self.use()])

    def function(self, name, result, parameters, is_escaping=False):
        names = [self.name() for _ in parameters]
        self.scope = [(each, kind.removeprefix("@escapes "), False) for each, kind in zip(names, parameters)]
        if parameters and self.random.random() < 0.7:
            body = "\n".join(self.store(["assign"], result) for _ in range(self.random.randrange(1, 5)))
        elif not parameters and self.random.random() < 0.8:
            body = self.nested(result)
        else:
            body = self.block(0, result)[1:-1]
        self.scope = [(each, kind.removeprefix("@escapes "), False) for each, kind in zip(names, parameters)]
        value = self.value(result)
        while value is None:
            value = self.new(result, 0) or self.value(result)
            if value is None:
                return None
        end = f"return sum +% {value};" if result == "int32" else f"_ = sum; return {value};"
        given = ", ".join(f"{kind} {each}" for each, kind in zip(names, parameters))
        uses = self.use() if result == "int32" else ""
        escapes = "@escapes " if is_escaping else ""
        return f"{escapes}{result} {name}({given}) {{ var int32 sum = 0;\n{body}\n{uses}\n{end} }}"


def keep(path):
    kept = tempfile.mkstemp(suffix=".cru", prefix="crucio-scopes-")[1]
    pathlib.Path(kept).write_text(pathlib.Path(path).read_text())
    return kept


def program(number):
    """Returns the problems, how many functions were tried and how many accepted."""
    chooser = random.Random(f"{seed} {number}")
    lines = [START]
    accepted = []
    entries = []
    tried = 0
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "scopes.cru")

        def errors(more):
            pathlib.Path(path).write_text("\n".join(lines + more))
            result = subprocess.run([compiler, "check", path], capture_output=True, text=True, timeout=60)
            if result.returncode not in (0, 1) or "bug in the compiler" in result.stderr:
                raise RuntimeError(f"program {number} with seed {seed}, exit code {result.returncode}: {result.stderr[-1000:]}")
            return result.stderr

        for step in range(5):
            is_entry = step >= 3
            made = []
            for i in range(40 if is_entry else 15):
                result = "int32" if is_entry else chooser.choice(TYPES)
                parameters = [] if is_entry else [chooser.choice(TYPES) for _ in range(chooser.randrange(1, 4))]
                parameters = [("@escapes " if chooser.random() < 0.2 else "") + kind for kind in parameters]
                tried += 1
                code = Maker(chooser, accepted).function(f"f{step}_{i}", result, parameters, chooser.random() < 0.1)
                if code:
                    made.append((code, (f"f{step}_{i}", result, parameters)))
            # Leaves out the lines with errors, until there are none.
            for _ in range(20):
                text = errors([code for code, _ in made])
                other = [line for line in text.splitlines() if ": error: " in line and
                         not re.search("may point to|may depend on|would keep a pointer|temporary value|points into|there is no 'v", line)]
                if other:
                    kept = keep(path)
                    return [f"{kept}: the test made code that is wrong:\n{other[0]}"], 0, 0
                bad = {int(line) for line in re.findall(r"scopes\.cru:(\d+):\d+: error", text)}
                if not bad:
                    break
                number_of_line = "\n".join(lines).count("\n") + 2
                better = []
                for code, signature in made:
                    parts = code.split("\n")
                    good = [part for i, part in enumerate(parts) if number_of_line + i not in bad]
                    if number_of_line + len(parts) - 1 not in bad:
                        better.append(("\n".join(good), signature))
                    number_of_line += len(parts)
                made = better
            else:
                made = []
            for code, signature in made:
                lines.append(code)
                (entries if is_entry else accepted).append(signature)
        text = errors([f"int32 g{i} = {name}();" for i, (name, _, _) in enumerate(entries)])
        problems = [f"program {number}: {line}\n" for line in text.splitlines()
                    if ": error: " in line and "too many steps" not in line and "nested too deeply" not in line]
        if problems:
            problems = [f"{keep(path)}: {problems[0]}"]
    return problems, tried, len(accepted) + len(entries)


def limit_memory():
    """Stops a compiler that takes all memory, so that the seed is known and not the whole machine stops."""
    try:
        import resource
    except ImportError:
        return  # Windows
    before = resource.getrlimit(resource.RLIMIT_AS)
    try:
        resource.setrlimit(resource.RLIMIT_AS, (3 << 30, before[1]))
        works = subprocess.run([compiler, "help"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    except (OSError, ValueError):
        works = False
    if not works:  # The sanitizers reserve more than any machine has.
        resource.setrlimit(resource.RLIMIT_AS, before)


def main():
    print(f"seed {seed}", flush=True)
    limit_memory()
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        results = list(pool.map(program, range(count)))
    problems = [problem for result in results for problem in result[0]]
    for problem in problems[:5]:
        print(problem)
    print(f"{sum(r[1] for r in results)} functions, {sum(r[2] for r in results)} accepted, {len(problems)} problems, seed {seed}")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
