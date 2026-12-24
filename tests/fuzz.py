#!/usr/bin/env python3
"""Damages the test programs at random and builds them. The compiler may report
errors, but it must never crash, hang, or make code that LLVM refuses. Programs
that are still valid must do the same in debug and release-safe mode.

usage: fuzz.py <crucio> [seconds] [seed]
"""

import concurrent.futures
import os
import pathlib
import platform
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time

TESTS = pathlib.Path(__file__).resolve().parent
compiler = str(pathlib.Path(sys.argv[1]).resolve())
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 30
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)
TOKEN = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|\w+|[+*-]%=?|<<=|>>=|\.\.=|\.\.\.|\.\.|[<>=!+*/%&|^-]=|&&|\|\||\?\?|<<|>>|\s+|.', re.S)
KINDS = [re.compile(kind, re.S) for kind in [
    r"[0-9].*", r"'.*'", r'".*"', r"u?int\d+|[ui]size|float\d+|char\d+|bool|string", r"[A-Z]\w*", r"\w+",
    r"[=!<>]=|[<>]", r"[-+*/%&|^]|[-+*]%|<<|>>", r"[-+*/%&|^]=|=", r"&&|\|\|", r"\.\.=?"]]
EXTRA = ["null", "0", "1", "-1", "255", "1.5", "'a'", '"text"', "true", "var", "&", "*", "?", "[]", "unsafe", "return",
         "break", "self", "Self", "void", "never", "int8", "uint128", "float16", "string", "[2]", "== null", "?? return",
         "{}", "[0; 3]", "[..]", ".length", "defer", "cast<int8>", "truncate<uint8>",
         '"{1}"', '"{', '}"', "{x}", ":x", ":>5.2", "Format", ": Formattable",
         "T", "<T>", "<int32>", ": Copyable", ": Ordered", "Equatable", "<T : Copyable>"]


def kind(token):
    return next((i for i, kind in enumerate(KINDS) if kind.fullmatch(token)), -1)


def split(path):
    # Lines that call printf stay whole, because C reads any memory if the
    # arguments do not match the format.
    text = re.sub(r"//.*", "", path.read_text())
    tokens = [token for line in text.splitlines(True) for token in ([line] if "printf" in line else TOKEN.findall(line))]
    # The values in a text are code as well.
    return [part for token in tokens
            for part in (['"', *TOKEN.findall(token[1:-1]), '"'] if token[0] == '"' and "{" in token else [token])]


def mutate(random, programs, broken):
    tokens = list(random.choice(programs if random.random() < 0.85 else broken))
    solid = [i for i, token in enumerate(tokens) if not token.isspace() and "printf" not in token]
    for _ in range(random.choice([1, 1, 1, 2, 3])):
        i, j = random.choice(solid), random.choice(solid)
        # Replacing like with like keeps more programs valid.
        same = [k for k in solid if kind(tokens[k]) == kind(tokens[i])]
        change = random.randrange(10)
        if change <= 5:
            tokens[i] = tokens[random.choice(same)]
        elif change == 6:
            tokens[i], tokens[j] = tokens[j], tokens[i]
        elif change == 7:
            tokens[i] = ""
        elif change == 8:
            tokens[i] = random.choice(EXTRA)
        else:
            tokens[i] = random.choice(EXTRA) + " " + tokens[i]
    return "".join(tokens)


def behavior(path, mode):
    """What a program prints and returns, or None if that may differ by mode."""
    built = subprocess.run([compiler, "build", "--mode", mode, "-o", path + mode, path], capture_output=True, text=True, timeout=20)
    if built.returncode:
        # A function whose body got lost is one that C should have.
        lost = re.findall(r"(?:undefined|unresolved external) symbol:? (\S+)", built.stderr)
        text = pathlib.Path(path).read_text(errors="replace")
        if lost and 'extern "C"' in text and all(re.search(rf"\b{re.escape(name)}(\([^{{;]*\))?;", text) for name in lost):
            return None
        return "does not link: " + built.stderr
    try:
        # Programs that write files must not meet those of others, or of an earlier run.
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as empty:
            result = subprocess.run([path + mode], capture_output=True, timeout=2, cwd=empty)
    except subprocess.TimeoutExpired:
        return None
    if b"out of memory" in result.stderr:
        return None
    # The sign of NaN is not defined, and too much recursion depends on the size of the stack frames.
    if result.returncode in (-11, 0xC00000FD):
        return None
    # Several threads can make the same mistake before the first one ends the program.
    lines = result.stderr.splitlines()
    error = b"\n".join(line for i, line in enumerate(lines) if line not in lines[:i])
    return f"{result.returncode} {result.stdout} {error}".replace("-nan", "nan")


def work(number, programs, broken, end, folder):
    chooser = random.Random(f"{seed} {number}")
    # The modules that a test program imports.
    shutil.copytree(TESTS / "programs" / "parts", os.path.join(folder, "parts"), dirs_exist_ok=True)
    tried = valid = 0
    problems = []
    path = os.path.join(folder, f"{number}.cru")
    again = None
    while (time.time() < end or again) and len(problems) < 3:
        text = again or mutate(chooser, programs, broken)
        # A program that asks for a very long run at compile time may have it.
        limit = 100 if "@stepLimit" in text else 20
        # The machines of the tests stand still at times, so only the second time counts, and it may take longer.
        if again:
            limit *= 5
        with open(path, "w") as file:
            file.write(text)
        mode = chooser.choice(["debug", "release-safe", "release-fast"])
        tried += 1
        try:
            result = subprocess.run([compiler, "build", "--kind", "object", "--mode", mode, "-o", path + ".o", path],
                                    capture_output=True, text=True, timeout=limit)
            bad = result.returncode not in (0, 1) or "bug in the compiler" in result.stderr
            valid += result.returncode == 0
            message = f"exit code {result.returncode}\n{result.stderr[-1500:]}"
            # Damaged calls to C may do anything, such as sorting with a wrong size, and
            # memory without a value can hold anything. So can the space between fields, and
            # addresses differ, which 'bitCast' shows. Clocks go on between two runs.
            if result.returncode == 0 and not any(word in text for word in ("malloc", "import c ", "uninitialized<", "bitCast<", "currentTime()", "steadyTime()")):
                debug, safe = behavior(path, "debug"), behavior(path, "release-safe")
                # 'printf' with a value of the wrong type prints what was left in a register,
                # so its programs have to print the same every time.
                if debug is not None and safe is not None and debug != safe and (
                        "printf(" not in text or (debug == behavior(path, "debug") and safe == behavior(path, "release-safe"))):
                    bad, message = True, f"debug: {debug[-700:]}\nrelease-safe: {safe[-700:]}"
        except subprocess.TimeoutExpired:
            bad, message = again is not None, "took too long"
            again = None if bad else text
        else:
            again = None
        if bad:
            kept = tempfile.mkstemp(suffix=".cru", prefix="crucio-fuzz-")[1]
            pathlib.Path(kept).write_text(text)
            shown = text if "CI" in os.environ else ""
            problems.append(f"{kept} ({mode}): {message}\n{shown}")
    return tried, valid, problems


def limit_memory():
    """Stops a compiler or a damaged program that takes all memory, before the whole machine stops."""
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
    programs = [split(path) for path in sorted((TESTS / "programs").glob("*.cru"))
                if f"// not on: {platform.system()}" not in path.read_text()]
    # These can never build, so they are chosen less often.
    broken = [split(path) for path in sorted((TESTS / "errors").glob("*.cru"))]
    end = time.time() + seconds
    workers = os.cpu_count()
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(workers) as pool:
        results = list(pool.map(lambda number: work(number, programs, broken, end, folder), range(workers)))
    problems = [problem for result in results for problem in result[2]]
    for problem in problems:
        print(problem)
    print(f"{sum(r[0] for r in results)} programs, {sum(r[1] for r in results)} of them valid, "
          f"{len(problems)} problems, seed {seed}")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
