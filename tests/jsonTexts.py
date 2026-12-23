#!/usr/bin/env python3
"""Compares 'std.json' with Python: random values, and random damage to them.

usage: jsonTexts.py <crucio> [count] [seed]
"""

import json
import os
import pathlib
import random
import subprocess
import sys
import tempfile

compiler = str(pathlib.Path(sys.argv[1]).resolve())
count = int(sys.argv[2]) if len(sys.argv) > 2 else 4000
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)
source = pathlib.Path(__file__).parent / "tools/copyJson.cru"


def text(chance):
    return "".join(chance.choice(["a", "Z", " ", '"', "\\", "/", "\n", "\t", "\x01", "ä", "€", "😀", "{", "}"])
                   for _ in range(chance.randrange(6)))


def value(chance, depth=0):
    kind = chance.randrange(5 if depth > 4 else 9)
    if kind < 2:
        return text(chance)
    if kind == 2:
        return chance.choice([None, True, False])
    if kind == 3:
        return chance.randrange(-(1 << chance.randrange(1, 53)), 1 << chance.randrange(1, 53))
    if kind == 4:
        return chance.choice([-1, 1]) * chance.random() * 10.0 ** chance.randrange(-300, 300)
    if kind < 7:
        return [value(chance, depth + 1) for _ in range(chance.randrange(5))]
    return {text(chance): value(chance, depth + 1) for _ in range(chance.randrange(5))}


def written(chance):
    line = json.dumps(value(chance), ensure_ascii=chance.random() < 0.5, separators=chance.choice([(",", ":"), (" ,\t", " : ")]))
    if chance.random() < 0.4:
        at = chance.randrange(len(line) + 1)
        end = min(len(line), at + chance.randrange(3))
        line = line[:at] + chance.choice(["", "", '"', "\\", "\\u12", "\\ud800", "[", "]", "{", "}", ",", ":", "0", "-", ".", "e5", "nul", "\x02"]) + line[end:]
    return line


def refuse(name):
    raise ValueError(name)


def finite(digits):
    if float(digits) in (float("inf"), float("-inf")):
        raise ValueError(digits)
    return float(digits)


def expected(line):
    """What Python reads. Objects stay lists, because a name can come twice."""
    try:
        return json.loads(line, object_pairs_hook=lambda pairs: ("object", pairs), parse_constant=refuse, parse_int=finite, parse_float=finite)
    except ValueError:
        return "wrong"


def same(one, other):
    if isinstance(one, str) and isinstance(other, str):
        # Half of a character becomes U+FFFD.
        return "".join("\ufffd" if "\ud800" <= x <= "\udfff" else x for x in one) == other
    if isinstance(one, (list, tuple)) and type(one) is type(other):
        return len(one) == len(other) and all(map(same, one, other))
    return type(one) is type(other) and one == other


def main():
    chance = random.Random(seed)
    lines = [written(chance) for _ in range(count)]
    lines += ["", " ", "01", "-", "1.", ".5", "1e", "+1", "tru", "truex", "[1,]", '{"a"}', '{"a":1,}', '"\\ud83d\\ude00"', "[" * 400 + "]" * 400, "[" * 100000]
    problems = 0
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "lines.json")
        with open(path, "w", encoding="utf-8", newline="\n") as file:
            file.write("\n".join(lines))
        for mode in ("debug", "release-safe", "release-fast"):
            result = subprocess.run([compiler, "run", "--mode", mode, str(source), path], capture_output=True, timeout=300)
            found = result.stdout.decode("utf-8", "replace").split("\n")[:-1]
            if result.returncode != 0 or len(found) != len(lines):
                print(f"{mode}: stopped with {result.returncode} after {len(found)} of {len(lines)} lines\n{result.stderr.decode()}")
                problems += 1
                continue
            for line, answer in zip(lines, found):
                wanted = "wrong" if len(line) > 50000 else expected(line)
                got = "wrong" if answer == "wrong" else expected(answer)
                if not same(wanted, got):
                    print(f"{mode}: {line[:200]!r} became {answer[:200]!r}")
                    problems += 1
    print(f"seed {seed}: {len(lines)} texts in 3 modes, {problems} problems")
    return problems != 0


if __name__ == "__main__":
    sys.exit(main())
