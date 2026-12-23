#!/usr/bin/env python3
"""Compares integer arithmetic in compiled programs with Python's exact integers,
for every type, operator, conversion and build mode, at and around the limits.

usage: arithmetic.py <crucio> [cases per type] [seed]

Every case runs in a function of its own. A case that must trap runs in a child
process, so one program can hold thousands of them. Needs a Unix system.
The same cases are computed while compiling as well, where a trap is an error.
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
count = int(sys.argv[2]) if len(sys.argv) > 2 else 400
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)
TYPES = [f"{sign}int{bits}" for sign in ("", "u") for bits in (8, 16, 32, 64, 128)] + ["usize", "isize"]


def limits(name):
    bits = 64 if name.endswith("size") else int(name.lstrip("uint"))
    return (0, 2**bits - 1, bits) if name[0] == "u" else (-(2 ** (bits - 1)), 2 ** (bits - 1) - 1, bits)


def wrap(value, name):
    low, high, bits = limits(name)
    return (value - low) % 2**bits + low


def divide(a, b):
    return None if b == 0 else abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)


def remainder(a, b):
    return None if b == 0 else a - b * divide(a, b)


def pick(random, name):
    low, high, bits = limits(name)
    near = random.choice([low, high, 0, 1 << random.randrange(bits)]) + random.randint(-2, 2)
    value = random.choice([near, random.randint(low, high), random.randint(-20, 20), random.getrandbits(random.randint(1, bits))])
    return min(max(value, low), high)


def cases(random):
    """Yields code with operands a and b, their types and values, the result type,
    and the result, which is None for a trap."""
    for name in TYPES:
        low, high, bits = limits(name)
        fits = lambda x: x if x is not None and low <= x <= high else None
        for _ in range(count):
            a, b = pick(random, name), pick(random, name)
            for op, result in [
                ("+", fits(a + b)), ("-", fits(a - b)), ("*", fits(a * b)),
                ("/", fits(divide(a, b))), ("%", remainder(a, b)),
                ("+%", wrap(a + b, name)), ("-%", wrap(a - b, name)), ("*%", wrap(a * b, name)),
                ("&", a & b), ("|", a | b), ("^", a ^ b),
            ]:
                if random.random() < 0.4:
                    yield f"a {op} b", name, a, name, b, name, result
            for op, result in [("<", a < b), ("<=", a <= b), (">", a > b), (">=", a >= b), ("==", a == b), ("!=", a != b)]:
                if random.random() < 0.2:
                    yield f"if (a {op} b) 1 else 0", name, a, name, b, "int32", int(result)
            other = random.choice(TYPES)
            shift = random.choice([pick(random, other), random.randint(0, min(bits + 1, 127))])
            valid = 0 <= shift < bits
            yield "a << b", name, a, other, shift, name, wrap(a << shift, name) if valid else None
            yield "a >> b", name, a, other, shift, name, a >> shift if valid else None
            yield "~a", name, a, name, b, name, wrap(~a, name)
            if low < 0:
                yield "-a", name, a, name, b, name, fits(-a)
            to = random.choice(TYPES)
            c = pick(random, other)
            yield f"cast<{to}>(b)", name, a, other, c, to, c if limits(to)[0] <= c <= limits(to)[1] else None
            if limits(to)[2] <= limits(other)[2]:
                yield f"truncate<{to}>(b)", name, a, other, c, to, wrap(c, to)
            if low < 0 or bits < 128:
                real = random.choice(["float32", "float64"])
                x = random.choice([-1, 0, high // 2, random.randint(-300, 300)]) * 1.0
                yield f"cast<{name}>(cast<{real}>(b))", name, a, "int32", max(min(int(x), 2**20), -2**20), name, fits(max(min(int(x), 2**20), -2**20))


def in_vector(random, case):
    """The same case as one element of a vector, where the others are all 1."""
    code, first, a, second, b, result, value = case
    if code.startswith("if"):
        return case
    length = random.choice([1, 2, 3, 4, 7, 16])
    place = random.randrange(length)
    code = re.sub(r"<(\w+)>", rf"<vector<\1, {length}>>", code)
    for name, kind in ("a", first), ("b", second):
        items = ", ".join(name if i == place else "1" for i in range(length))
        code = re.sub(rf"\b{name}\b", f"cast<vector<{kind}, {length}>>([{items}])", code, count=1)
    return f"({code})[{place}]", first, a, second, b, result, value


on_windows = os.name == "nt"
TRAPS = """
extern "C" {
    int32 fork(); int32 waitpid(int32 id, *var int32 status, int32 options);
    never _exit(int32 code); int32 close(int32 file);
    ?(void(int32)) signal(int32 number, void(int32) handler);
}
// Ends without a crash report, which some systems take long to write.
extern "C" void stopped(int32 number) { _exit(42); }
void expectTrap(void() run, int32 number) {
    val child = fork();
    if (child == 0) { _ = close(2); _ = unsafe signal(6, stopped); run(); _exit(0); }
    var int32 status = 0;
    _ = unsafe waitpid(child, &var status, 0);
    if (status != 42 << 8) { wrong(number); }
}"""


def write(found, mode):
    lines = ['extern "C" { int32 printf(*char8 format, ...); int32 sscanf(*char8 text, *char8 format, ...); }']
    calls = []
    # C is given the address of `nothing`, so the optimizer cannot know that it
    # stays 0 and cannot compute these cases while compiling.
    hidden = lambda name, value, i: f"{value} +% truncate<{name}>(nothing)" if i % 2 else value
    for i, (code, first, a, second, b, result, value) in enumerate(found):
        if value is None:
            if mode != "release-fast" and not on_windows:
                lines.append(f"void t{i}() {{ var {first} a = {hidden(first, a, i)}; var {second} b = {hidden(second, b, i)}; ignore(if (({code}) == 0) 1 else 2); }}")
                calls.append(f"expectTrap(t{i}, {i});")
        else:
            lines.append(f"void t{i}() {{ var {first} a = {hidden(first, a, i)}; var {second} b = {hidden(second, b, i)}; {result} r = {code}; "
                         f"if (r != {value}) {{ wrong({i}); }} }}")
            calls.append(f"t{i}();")
    # Windows has no fork(), so only tests/run.py checks traps there.
    if not on_windows:
        lines.append(TRAPS)
    lines.append("""
var int128 nothing = 0;
var int32 failures = 0;
var int32 sink = 0;
void ignore(int32 x) { sink = x; }
void wrong(int32 i) { failures += 1; _ = unsafe printf("%d\\n", i); }
""")
    # Several smaller functions compile faster than one that is very long.
    groups = [calls[i:i + 200] for i in range(0, len(calls), 200)]
    for i, group in enumerate(groups):
        lines.append(f"void g{i}() {{ {' '.join(group)} }}")
    lines.append(f"int32 main() {{ _ = unsafe sscanf(\"\", \"%d\", &var nothing); {' '.join(f'g{i}();' for i in range(len(groups)))} return if (failures == 0) 0 else 1; }}")
    return "\n".join(lines)


def run(found, mode):
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "arithmetic.cru")
        with open(path, "w") as file:
            file.write(write(found, mode))
        output = os.path.join(folder, "program.exe")
        built = subprocess.run([compiler, "build", "--mode", mode, "-o", output, path], capture_output=True, text=True)
        if built.returncode:
            return [f"{mode}: does not build\n{built.stderr[:3000]}"]
        result = subprocess.run([output], capture_output=True, text=True)
    problems = [f"{mode}: {found[int(line)]}" for line in result.stdout.split()]
    if not problems and result.returncode:
        problems.append(f"{mode}: stopped with {result.returncode}\n{result.stderr[-500:]}")
    return problems


def compute(found):
    """Computes the cases while compiling."""
    lines = ["void differs() { val zero = 0; _ = 1 / zero; }"]
    for i, (code, first, a, second, b, result, value) in enumerate(found):
        lines.append(f"{result} f{i}({first} a, {second} b) {{ return {code}; }} comptime {{ "
                     + (f"_ = f{i}({a}, {b});" if value is None else f"if (f{i}({a}, {b}) != {value}) {{ differs(); }}") + " }")
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "arithmetic.cru")
        with open(path, "w") as file:
            file.write("\n".join(lines))
        result = subprocess.run([compiler, "check", path], capture_output=True, text=True)
    failed = {int(line) - 2 for line in re.findall(r"arithmetic\.cru:(\d+):\d+: error: this block must be", result.stderr)}
    expected = {i for i, case in enumerate(found) if case[-1] is None}
    problems = [f"while compiling: {found[i]}" for i in sorted(failed ^ expected)]
    if result.stderr.count(": error: ") != len(failed):
        problems.append(f"while compiling: other errors\n{result.stderr[:1000]}")
    return problems


def main():
    pick = random.Random(seed)
    found = [case if pick.random() < 0.6 else in_vector(pick, case) for case in cases(pick)]
    parts = [found[i:i + 1500] for i in range(0, len(found), 1500)]
    jobs = [(part, mode) for part in parts for mode in ("debug", "release-safe", "release-fast")]
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        problems = [problem for result in pool.map(lambda job: run(*job), jobs) for problem in result]
        # The compiler shows the first 200 errors.
        parts = [found[i:i + 400] for i in range(0, len(found), 400)]
        problems += [problem for result in pool.map(compute, parts) for problem in result]
    for problem in problems[:10]:
        print(problem)
    traps = sum(case[-1] is None for case in found)
    print(f"{len(found)} cases ({traps} traps) in 3 modes and while compiling, {len(problems)} wrong, seed {seed}")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
