#!/usr/bin/env python3
"""Compares lists, maps and sets with those of Python.

Makes programs that change them at random, and compares what is in them after
every few steps. The debug allocator checks the use of memory meanwhile.

usage: collections.py <compiler> [programs] [seed]
"""

import concurrent.futures
import os
import pathlib
import random
import subprocess
import sys
import tempfile

compiler = str(pathlib.Path(sys.argv[1]).resolve())
count = int(sys.argv[2]) if len(sys.argv) > 2 else 12
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)

START = """
import std.console;
import std.collections;
struct Pair { int32 number; string name; bool flag; }
"""


class Dense:
    """A map that keeps its keys in a row, as the library does."""

    def __init__(self):
        self.keys, self.values = [], []

    def set(self, key, value):
        if key in self.keys:
            place = self.keys.index(key)
            old, self.values[place] = self.values[place], value
            return old
        self.keys.append(key)
        self.values.append(value)
        return None

    def remove(self, key):
        if key not in self.keys:
            return None
        place = self.keys.index(key)
        old = self.values[place]
        for each in (self.keys, self.values):
            each[place] = each[-1]
            each.pop()
        return old


def function(pick, name, kind):
    """One function that returns a number for all that it saw, and that number."""
    width = pick.choice([6, 40, 300])

    def key():
        number = pick.randrange(width) - width // 3
        if kind == "int32":
            return number, str(number)
        if kind == "string":
            text = "x" * (number % 19) + str(number)
            return text, f'"{text}"'
        flag = pick.random() < 0.5
        return (number, flag), f'Pair {{ number = {number}, name = "n{number % 3}", flag = {str(flag).lower()} }}'

    lines = ["var list = collections.List<int32>.create();",
             "defer list.release();", f"var map = collections.Map<{kind}, int32>.create();", "defer map.release();",
             f"var seen = collections.Set<{kind}>.create();", "defer seen.release();", "var uint64 sum = 0;"]
    items, known, seen = [], Dense(), Dense()
    total = 0

    def note(code, value):
        nonlocal total
        lines.append(f"sum = sum *% 31 +% truncate<uint64>(cast<int128>({code}) + 1000);")
        total = (total * 31 + int(value) + 1000) % (1 << 64)

    growth = pick.choice([0.35, 0.5, 0.7])
    for step in range(pick.choice([20, 200, 600])):
        value = pick.randrange(1000)
        way = pick.randrange(12)
        code, text = key()
        if way < 3:
            if pick.random() < growth or not items:
                place = pick.randrange(len(items) + 1)
                lines.append(f"list.insertAt({place}, {value});" if pick.random() < 0.5 or place < len(items) else f"list.append({value});")
                items.insert(place, value)
            else:
                place = pick.randrange(len(items))
                removal = pick.randrange(3)
                if removal == 0:
                    note(f"list.removeAt({place})", items.pop(place))
                elif removal == 1:
                    old, items[place] = items[place], items[-1]
                    items.pop()
                    note(f"list.removeAtUnordered({place})", old)
                else:
                    note("list.removeLast() ?? -1", items.pop())
        elif way < 8:
            if pick.random() < growth:
                if pick.random() < 0.5:
                    lines.append(f"map.set({text}, {value});")
                    known.set(code, value)
                elif pick.random() < 0.5:
                    old = known.set(code, value)
                    note(f"map.replace({text}, {value}) ?? -1", -1 if old is None else old)
                else:
                    if code not in known.keys:
                        known.set(code, 5)
                    known.values[known.keys.index(code)] += 3
                    lines.append(f"*map.getOrAdd({text}, 5) += 3;")
            else:
                old = known.remove(code)
                note(f"map.remove({text}) ?? -1", -1 if old is None else old)
        elif way < 10:
            if pick.random() < growth:
                note(f"if (seen.add({text})) 1 else 0", seen.set(code, 0) is None)
            else:
                note(f"if (seen.remove({text})) 1 else 0", seen.remove(code) is not None)
        elif way == 10:
            note(f"map.get({text}) ?? -7", known.values[known.keys.index(code)] if code in known.keys else -7)
            note(f"if (seen.contains({text})) 1 else 0", code in seen.keys)
        elif pick.random() < 0.05:
            lines += ["map.clear();", "seen.clear();", "list.clear();"]
            items, known, seen = [], Dense(), Dense()
        if step % 40 == 0:
            for call, wanted in [("list.items()", items), ("map.values()", known.values)]:
                lines.append(f"for (x in {call}) {{ sum = sum *% 31 +% truncate<uint64>(cast<int128>(x) + 1000); }}")
                for value in wanted:
                    total = (total * 31 + value + 1000) % (1 << 64)
            note("seen.count()", len(seen.keys))
    field = {"int32": "x", "string": "x.length", "Pair": "x.number"}[kind]
    for call, wanted in [("map.keys()", known.keys), ("seen.items()", seen.keys)]:
        lines.append(f"for (x in {call}) {{ sum = sum *% 31 +% truncate<uint64>(cast<int128>({field}) + 1000); }}")
        for value in wanted:
            number = value if kind == "int32" else len(value) if kind == "string" else value[0]
            total = (total * 31 + number + 1000) % (1 << 64)
    return f"uint64 {name}() {{\n" + "\n".join(lines) + "\nreturn sum;\n}\n", total


def program(number):
    pick = random.Random(f"{seed} {number}")
    parts, wanted = [], []
    for i in range(12):
        code, total = function(pick, f"f{i}", pick.choice(["int32", "string", "Pair"]))
        parts.append(code)
        wanted.append(total)
    main = "".join(f'console.printLine("{{f{i}()}}{" {comptime f" + str(i) + "()}" if i < 4 else ""}");\n' for i in range(12))
    expected = [f"{total} {total}" if i < 4 else str(total) for i, total in enumerate(wanted)]
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "collections.cru")
        pathlib.Path(path).write_text(START + "".join(parts) + "int32 main() {\n" + main + "return 0;\n}\n")
        mode = ["debug", "release-safe", "release-fast"][number % 3]
        result = subprocess.run([compiler, "run", "--mode", mode, path], capture_output=True, text=True, timeout=300)
        if result.stdout.split("\n")[:-1] != expected or result.returncode != 0 or result.stderr:
            kept = tempfile.mkstemp(suffix=".cru", prefix="crucio-collections-")[1]
            pathlib.Path(kept).write_text(pathlib.Path(path).read_text())
            wrong = [i for i, line in enumerate(result.stdout.split("\n")[:12]) if line != expected[i]]
            return f"{kept} ({mode}): functions {wrong} differ\n{result.stderr[:600]}"
    return None


def main():
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        problems = [problem for problem in pool.map(program, range(count)) if problem]
    for problem in problems[:5]:
        print(problem)
    print(f"{count} programs, {len(problems)} problems, seed {seed}")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
