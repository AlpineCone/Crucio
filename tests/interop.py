#!/usr/bin/env python3
"""Passes random structs and unions between C and Crucio in both directions, and
checks that every field arrives and that both sides agree on size and alignment.

usage: interop.py <crucio> [types] [seed]
"""

import concurrent.futures
import os
import pathlib
import random
import subprocess
import sys
import tempfile

MODES = ["debug", "release-safe", "release-fast"]
compiler = str(pathlib.Path(sys.argv[1]).resolve())
total = int(sys.argv[2]) if len(sys.argv) > 2 else 120
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 30)
PER_PROGRAM = 12

# The type in C, and a value that is written the same way in both languages.
SCALARS = {
    "signed char": lambda r: str(r.randint(-128, 127)),
    "unsigned char": lambda r: str(r.randint(0, 255)),
    "short": lambda r: str(r.randint(-(1 << 15), (1 << 15) - 1)),
    "unsigned short": lambda r: str(r.randint(0, (1 << 16) - 1)),
    "int": lambda r: str(r.randint(-(1 << 31) + 1, (1 << 31) - 1)),
    "unsigned": lambda r: str(r.randint(0, (1 << 32) - 1)),
    "long long": lambda r: str(r.randint(-(1 << 63) + 1, (1 << 63) - 1)),
    "size_t": lambda r: str(r.randint(0, (1 << 63) - 1)),
    "float": lambda r: str(r.randint(-1000, 1000) / 4),
    "double": lambda r: str(r.randint(-100000, 100000) / 8),
    "_Bool": lambda r: r.choice(["true", "false"]),
}


class Record:
    """A struct or union. `leaves` are (path, value), and `literal` is the same
    value as an expression of Crucio."""

    def __init__(self, r, name, others):
        self.name = name
        self.unsafe = False
        self.leaves = []
        members = []
        given = []
        kind = r.choice(["struct"] * 5 + ["union"])
        count = r.randint(1, 6)
        chosen = r.randrange(count)
        for i in range(count):
            field = f"f{i}"
            counts = kind == "struct" or i == chosen
            choice = r.random()
            if choice < 0.2 and others:
                other = r.choice(others)
                members.append(f"{other.name} {field};")
                if counts:
                    self.leaves += [(f"{field}.{path}", value) for path, value in other.leaves]
                    given.append(f"{field} = {other.literal}")
                    self.unsafe |= other.unsafe
            elif choice < 0.35:
                scalar = r.choice(list(SCALARS))
                values = [SCALARS[scalar](r) for _ in range(r.randint(1, 4))]
                members.append(f"{scalar} {field}[{len(values)}];")
                if counts:
                    self.leaves += [(f"{field}[{k}]", value) for k, value in enumerate(values)]
                    given.append(f"{field} = [{', '.join(values)}]")
            elif choice < 0.45 and kind == "struct":
                # The fields of an unnamed union belong to the struct around it.
                a, b = r.choice(list(SCALARS)), r.choice(list(SCALARS))
                value = SCALARS[a](r)
                members.append(f"union {{ {a} {field}; {b} {field}other; }};")
                self.leaves.append((field, value))
                given.append(f"{field} = {value}")
                self.unsafe = True
            elif choice < 0.52 and kind == "struct":
                members.append(f"unsigned {field} : {r.randint(1, 31)};")
            else:
                scalar = r.choice(list(SCALARS))
                value = SCALARS[scalar](r)
                align = f"_Alignas({r.choice([8, 16])}) " if r.random() < 0.08 else ""
                members.append(f"{align}{scalar} {field};")
                if counts:
                    self.leaves.append((field, value))
                    given.append(f"{field} = {value}")
        self.unsafe |= kind == "union" and count > 1
        packed = "__attribute__((packed)) " if r.random() < 0.15 else ""
        self.declaration = f"typedef {kind} {packed}{{ {' '.join(members)} }} {name};"
        r.shuffle(given)
        self.literal = f"c.{name} {{ {', '.join(given)} }}"

    def in_c(self):
        n = self.name
        sets = " ".join(f"r.{path} = {literal(value)};" for path, value in self.leaves)
        checks = " && ".join(f"v.{path} == {literal(value)}" for path, value in self.leaves) or "1"
        return f"""{self.declaration}
static inline {n} make{n}(void) {{ {n} r; __builtin_memset(&r, 0, sizeof r); {sets} return r; }}
static inline int check{n}({n} v) {{ return {checks}; }}
static inline int read{n}(const {n}* v0) {{ {n} v = *v0; return {checks}; }}
static inline size_t size{n}(void) {{ return sizeof({n}); }}
static inline size_t align{n}(void) {{ return _Alignof({n}); }}
"""


def literal(value):
    """Large numbers need a suffix in C."""
    if "." in value or value in ("true", "false"):
        return {"true": "1", "false": "0"}.get(value, value)
    return value + ("ll" if int(value) < 1 << 63 else "ull")


def program(r):
    records = []
    for i in range(PER_PROGRAM):
        records.append(Record(r, f"S{i}", records))
    header = "#include <stddef.h>\n" + "".join(record.in_c() for record in records)
    lines = []
    constants = []
    for i, record in enumerate(records):
        n = record.name
        a, b = r.choice(records), r.choice(records)
        header += (f"static inline int mix{i}(int x, {a.name} v, double y, {n} w, signed char z, {b.name} u) "
                   f"{{ return x == 1 && check{a.name}(v) && y == 2.5 && check{n}(w) && z == -3 && check{b.name}(u); }}\n")
        constants.append(f"c.{n} g{i} = {record.literal};\nstruct H{i} {{ int8 before; [2]c.{n} values; int8 after; }}\n")
        checks = [f"c.check{n}(v{i}) == 1", f"unsafe c.read{n}(&v{i}) == 1", f"c.check{n}({record.literal}) == 1",
                  f"c.check{n}(g{i}) == 1", f"unsafe c.read{n}(&g{i}) == 1",
                  f"c.check{n}(h{i}.values[1]) == 1", f"h{i}.before == 1 && h{i}.after == 2",
                  f"sizeOf<c.{n}>() == c.size{n}()", f"alignOf<c.{n}>() == c.align{n}()",
                  f"c.mix{i}(1, {a.literal}, 2.5, v{i}, -3, c.make{b.name}()) == 1"]
        for path, value in record.leaves:
            checks.append(f"(unsafe v{i}.{path}) == {value}")
        lines.append(f"    val v{i} = c.make{n}();")
        lines.append(f"    val h{i} = H{i} {{ before = 1, values = [g{i}, v{i}], after = 2 }};")
        lines += [f"    if (!({check})) {{ failed({i}, {k}); }}" for k, check in enumerate(checks)]
    source = ('import c "types.h" as c;\nimport c "stdio.h" as stdio;\n' + "".join(constants) +
              'void failed(int32 record, int32 check) { _ = unsafe stdio.printf("S%d: check %d\\n", record, check); }\n'
              "void main() {\n" + "\n".join(lines) + '\n    _ = unsafe stdio.puts("done");\n}\n')
    return header, source


def run(number):
    header, source = program(random.Random(f"{seed}/{number}"))
    problems = []
    with tempfile.TemporaryDirectory() as folder:
        pathlib.Path(folder, "types.h").write_text(header)
        path = pathlib.Path(folder, "main.cru")
        path.write_text(source)
        for mode in MODES:
            result = subprocess.run([compiler, "run", "--mode", mode, str(path)], capture_output=True, text=True,
                                    timeout=120)
            if result.stdout != "done\n" or result.stderr or result.returncode != 0:
                problems.append(f"program {number}, {mode}:\n{result.stdout}{result.stderr}")
    return problems, header + source


def main():
    count = (total + PER_PROGRAM - 1) // PER_PROGRAM
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for problems, text in pool.map(run, range(count)):
            if problems and failed == 0:
                print(text)
            for problem in problems:
                print(problem)
            failed += bool(problems)
    print(f"{count * PER_PROGRAM} types in {count} programs, {failed} programs failed, seed {seed}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
