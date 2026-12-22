#!/usr/bin/env python3
"""Checks that the compiler lets no resource get lost and none be used twice.

Makes random functions that pass resources around, and runs those that the
compiler accepts while compiling. Every resource writes down in a log when it is
made and released, and the log must balance in the end.

usage: moves.py <compiler> [programs] [seed]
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
count = int(sys.argv[2]) if len(sys.argv) > 2 else 60
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)

START = """
struct Log { [2000]int32 states; int32 made; int32 wrong; int32 rounds; }
enum Problem { Bad }
resource struct R {
    int32 id; *var Log log;
    void close(self) { if (self.log.states[self.id] != 1) { self.log.wrong += 1; } self.log.states[self.id] = 2; }
    void look(*self) { if (self.log.states[self.id] != 1) { self.log.wrong += 1; } }
}
R make(*var Log log) {
    val id = log.made;
    log.made += 1;
    log.states[id] = 1;
    return R { id = id, log = log };
}
resource struct Two {
    R a; R b;
    void close(self) { self.b.close(); self.a.close(); }
    R first(self) { self.b.close(); return self.a; }
}
resource enum Any {
    One(R r), Both(Two two), None,
    void close(self) { switch (self) { .One(r) => { r.close(); } .Both(t) => { t.close(); } .None => {} } }
}
void closeMaybe(?R r) { if (r != null) { r.close(); } }
R same(R r) { return r; }
R choose(bool first, R a, R b) { if (first) { b.close(); return a; } a.close(); return b; }
!R tryMake(*var Log log, int32 n) { if (n % 3 == 0) { fail Problem.Bad; } return make(log); }
!R tryPass(R r, int32 n) { if (n % 3 == 1) { r.close(); fail Problem.Bad; } return r; }
!void mayFail(int32 n) { if (n % 4 == 0) { fail Problem.Bad; } }
?R none() { return null; }
?R wrap(R r) { return r; }
int32 finish(*Log log) {
    var int32 lost = 0;
    for (i in 0..log.made) { if (log.states[i] != 2) { lost += 1; } }
    if (log.wrong + lost > 0) { return [1, 2][log.made + 5]; }
    return log.made;
}
"""


class Maker:
    def __init__(self, chooser):
        self.random = chooser
        self.names = 0
        self.scopes = []  # lists of [name, type, whether it is a var]
        self.loops = 0

    def name(self):
        self.names += 1
        return f"v{self.names}"

    def condition(self):
        # The counter makes the ways through the code differ.
        return f"n % {self.random.randrange(2, 5)} == {self.random.randrange(2)}"

    def owned(self, kind=None):
        return [each for scope in self.scopes for each in scope if kind in (None, each[1])]

    def forget(self, item):
        """Leaves a mistake in sometimes, which the compiler must find."""
        if self.random.random() < 0.95:
            for scope in self.scopes:
                if item in scope:
                    scope.remove(item)

    def value(self, kind, depth=0):
        pick = self.random
        found = self.owned(kind)
        if found and pick.random() < 0.5:
            item = pick.choice(found)
            self.forget(item)
            return item[0]
        if kind == "R":
            ways = ["make(log)"] * 3 if depth > 1 else ["make(log)", "same", "choose", "if", "first", "try", "try", "pass", "catch", "coalesce", "switch"]
            way = pick.choice(ways)
            if way == "same":
                return f"same({self.value('R', depth + 1)})"
            if way == "choose":
                return f"choose({self.condition()}, {self.value('R', depth + 1)}, {self.value('R', depth + 1)})"
            if way == "if":
                return f"(if ({self.condition()}) {self.value('R', depth + 1)} else make(log))"
            if way == "first":
                return f"{self.value('Two', depth + 1)}.first()"
            if way == "try":
                return "try tryMake(log, n)"
            if way == "pass":
                return f"try tryPass({self.value('R', depth + 1)}, n)"
            if way == "catch":
                return f"(tryMake(log, n) catch (_) {self.value('R', depth + 1)})"
            if way == "coalesce":
                return f"({self.value('?R', depth + 1)} ?? {self.value('R', depth + 1)})"
            if way == "switch":
                return f"(switch ({self.value('Any', depth + 1)}) {{ .One(x{self.names}) => x{self.names}, .Both(y{self.names}) => y{self.names}.first(), .None => make(log), }})"
            return way
        if kind == "Two":
            return f"Two {{ a = {self.value('R', depth + 1)}, b = {self.value('R', depth + 1)} }}"
        if kind == "?R":
            return "none()" if pick.random() < 0.3 else f"wrap({self.value('R', depth + 1)})"
        way = pick.choice(["One", "Both", "None"])
        return "Any.None" if way == "None" else f"Any.{way}({self.value('R' if way == 'One' else 'Two', depth + 1)})"

    def release(self, item):
        return f"closeMaybe({item[0]});" if item[1] == "?R" else f"{item[0]}.close();"

    def block(self, depth):
        self.scopes.append([])
        lines = [self.statement(depth) for _ in range(self.random.randrange(1, 6))]
        for item in list(self.scopes[-1]):
            if self.random.random() < 0.97:
                lines.append(self.release(item))
        self.scopes.pop()
        return " ".join(lines)

    def leave(self, jump, scopes):
        """Releases what must be gone before a jump."""
        lines = [self.release(item) for scope in scopes for item in scope if self.random.random() < 0.97]
        return " ".join(lines + [jump])

    def statement(self, depth):
        pick = self.random
        way = pick.choice(["declare"] * 5 + ["close", "look", "assign", "defer", "defer", "errdefer", "try", "leave"] + (["if", "loop", "block"] if depth < 3 else []))
        if way == "declare":
            kind = pick.choice(["R", "R", "Two", "?R", "Any"])
            value = self.value(kind)
            item = [self.name(), kind, pick.random() < 0.4]
            self.scopes[-1].append(item)
            return f"{'var ' if item[2] else ''}{kind} {item[0]} = {value};"
        found = self.owned()
        if way in ("close", "assign", "defer", "errdefer", "look") and found:
            item = pick.choice(found)
            if way == "look":
                return f"{item[0]}.look();" if item[1] == "R" else ""
            if way == "close":
                self.forget(item)
                return self.release(item)
            if way == "assign":
                return f"{self.release(item)} {item[0]} = {self.value(item[1])};" if item[2] else ""
            if way == "errdefer":
                self.scopes[-1] = [each for each in self.scopes[-1] if each != item] if pick.random() < 0.3 else self.scopes[-1]
                return f"errdefer {self.release(item)}"
            if item in self.scopes[-1]:
                self.forget(item)
                return f"defer {self.release(item)}"
            return ""
        if way == "try":
            return "try mayFail(n);"
        if way == "leave":
            if self.loops and pick.random() < 0.7:
                return f"if ({self.condition()}) {{ {self.leave(pick.choice(['break;', 'continue;']), self.scopes[self.loops:])} }}"
            return f"if ({self.condition()}) {{ {self.leave('return;', self.scopes)} }}"
        if way == "if":
            before = [list(scope) for scope in self.scopes]
            first = self.block(depth + 1)
            after = self.scopes
            self.scopes = before
            second = self.block(depth + 1)
            gone = [item for a, b in zip(after, self.scopes) for item in b if item not in a]
            other = [item for a, b in zip(after, self.scopes) for item in a if item not in b]
            self.scopes = [[item for item in b if item in a] for a, b in zip(after, self.scopes)]
            return (f"if ({self.condition()}) {{ {first} {' '.join(map(self.release, other))} }} "
                    f"else {{ {second} {' '.join(map(self.release, gone))} }}")
        if way == "loop":
            before, outer = [list(scope) for scope in self.scopes], self.loops
            if pick.random() < 0.9:
                self.scopes = [[] for _ in self.scopes]
            self.loops = len(self.scopes)
            body = self.block(depth + 1)
            self.loops, self.scopes = outer, before
            return f"for (_ in 0..3) {{ n = n * 5 % 1000 + 1; {body} }}"
        if way == "block":
            return f"{{ {self.block(depth + 1)} }}"
        return ""

    def function(self, name):
        self.scopes = [[]]
        lines = [self.statement(0) for _ in range(self.random.randrange(2, 9))]
        lines += [self.release(item) for item in self.scopes[0]]
        body = " ".join(line for line in lines if line)
        return (f"!void {name}(*var Log log, int32 start) {{ var n = start; try mayFail(1); {body} n += 1; }}\n"
                f"int32 run_{name}() {{ var Log log; for (i in 0..12) {{ {name}(&var log, i) catch (_) {{}}; }} return finish(&log); }}")


def keep(text):
    kept = tempfile.mkstemp(suffix=".cru", prefix="crucio-moves-")[1]
    pathlib.Path(kept).write_text(text)
    return kept


def program(number):
    """Returns the problems, how many functions were tried and how many accepted."""
    chooser = random.Random(f"{seed} {number}")
    made = [Maker(chooser).function(f"f{i}").replace("var Log log;", "var log = Log { states = [0; 2000], made = 0, wrong = 0, rounds = 0 };") for i in range(60)]
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "moves.cru")

        def errors(parts):
            text = START + "\n".join(parts)
            pathlib.Path(path).write_text(text)
            result = subprocess.run([compiler, "check", path], capture_output=True, text=True, timeout=100)
            if result.returncode not in (0, 1) or "bug in the compiler" in result.stderr:
                raise RuntimeError(f"{keep(text)}: {result.stderr[-1000:]}")
            return text, [line for line in result.stderr.splitlines() if ": error: " in line]

        good = made
        first = START.count("\n") + 1
        for _ in range(10):
            text, found = errors(good)
            other = [line for line in found if not re.search("used up|resource|would be lost|cannot fail", line)]
            if other:
                return [f"{keep(text)}: the test made code that is wrong:\n{other[0]}"], 0, 0
            if not found:
                break
            bad = {(int(line) - first) // 2 for line in re.findall(r"moves\.cru:(\d+):", "\n".join(found))}
            good = [each for i, each in enumerate(good) if i not in bad]
        names = [re.search(r"run_\w+", each)[0] for each in good]
        text, found = errors(good + [f"int32 result{i} = {name}();" for i, name in enumerate(names)])
        found = [line for line in found if "too many steps" not in line]
        problems = [f"{keep(text)}: {found[0]}"] if found else []
    return problems, len(made), len(good)


def main():
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        results = list(pool.map(program, range(count)))
    problems = [problem for result in results for problem in result[0]]
    for problem in problems[:5]:
        print(problem)
    print(f"{sum(r[1] for r in results)} functions, {sum(r[2] for r in results)} accepted, {len(problems)} problems, seed {seed}")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
