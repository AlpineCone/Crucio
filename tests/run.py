#!/usr/bin/env python3
"""Runs every program in tests/programs in all build modes, checks that broken
programs give exactly the expected errors, and that mistakes at run time stop the
program with the right message.

usage: run.py <crucio> [part of a name]

CRUCIO_TEST_OPTIONS holds options for each build, such as `--self-contained` or
`--target aarch64-linux`, and CRUCIO_TEST_RUNNER a program that starts what was
built, such as `qemu-aarch64`. Tests that need the libraries of the system or a
build of another kind are left out then.
"""

import concurrent.futures
import glob
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tempfile

TESTS = pathlib.Path(__file__).resolve().parent
MODES = ["debug", "release-safe", "release-fast"]
compiler = str(pathlib.Path(sys.argv[1]).resolve())
wanted = sys.argv[2] if len(sys.argv) > 2 else ""


options = os.environ.get("CRUCIO_TEST_OPTIONS", "").split()
runner = os.environ.get("CRUCIO_TEST_RUNNER", "").split()
target = " ".join(options)
system = "Windows" if "windows" in target else "Darwin" if "macos" in target else "Linux" if "linux" in target else platform.system()


def crucio(command, *arguments):
    more = options if command != "check" else []
    if runner and command in ("run", "test"):
        more = [*more, "--runner", *runner]
    return subprocess.run([compiler, command, *more, *arguments], capture_output=True, text=True, timeout=60)


def program(path, mode):
    """`// output: a b` stands for the words a and b, wherever the lines end. In a file
    with `// prints: a b`, each of those is a whole line instead. `// exit: 3` is for
    the exit code, `// stderr: a b` for a line of the error output, `sources: a.c` for
    C files, and `// not on: Darwin` for a system that cannot run it."""
    text = path.read_text()
    lines = re.findall(r"// prints: ?(.*)", text)
    output = lines or [word for line in re.findall(r"// output: (.*)", text) for word in line.split()]
    code = int((re.findall(r"// exit: (\d+)", text) or ["0"])[0])
    sources = [str(path.parent / name) for line in re.findall(r"sources: (.*)", text) for name in line.split()]
    result = crucio("run", "--mode", mode, *sources, str(path))
    printed = [line.rstrip() for line in result.stdout.splitlines()] if lines else result.stdout.split()
    problems = []
    if output != printed:
        first = next((i for i, (a, b) in enumerate(zip(output, printed)) if a != b), min(len(output), len(printed)))
        problems.append(f"value {first + 1}: expected {output[first:first + 1]}, printed {printed[first:first + 1]}")
    if result.returncode != code:
        problems.append(f"exit code {result.returncode} instead of {code}")
    if result.stderr.strip() != "\n".join(re.findall(r"// stderr: (.*)", text)):
        problems.append(result.stderr.strip() or "no error output")
    return problems


def errors(path):
    """`// error: text` expects an error on its line whose message has this text,
    and `// error on Unix: text` does so only there. `// warning: text` expects exactly this warning."""
    expected = []
    mark = "// error: "
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if os.name != "nt":
            line = line.replace("// error on Unix: ", mark)
        expected += [(number, message.strip()) for message in line.split(mark)[1:]]
    result = crucio("check", str(path))
    warned = [(int(line), message) for line, message in re.findall(r"^.*?:(\d+):\d+: warning: (.*)$", result.stderr, re.M)]
    missing = [(number, message) for number, line in enumerate(path.read_text().splitlines(), 1)
               for message in re.findall(r"// warning: (.*?)(?= // warning: |$)", line)
               if (number, message) not in warned]
    if missing:
        return [f"line {number}: no warning '{message}'" for number, message in missing]
    found = [(int(line), message) for line, message in re.findall(r"^.*?:(\d+):\d+: error: (.*)$", result.stderr, re.M)]
    problems = []
    for number, message in expected:
        match = next((f for f in found if f[0] == number and message in f[1]), None)
        if match:
            found.remove(match)
        else:
            problems.append(f"line {number}: no error '{message}'")
    problems += [f"line {number}: unexpected error '{message}'" for number, message in found]
    if result.returncode != (1 if expected else 0):
        problems.append(f"exit code {result.returncode}")
    return problems


TRAP_START = """struct Pair { int32 a; int32 b; } enum Color { Red = 1, Green, Blue = 200 }
extern "C" int32 puts(*char8 text);
void use(int64 x) {}
int32 main() {
    var int32 zero = 0;
    var int32 one = 1;
    var [4]int32 array = [1, 2, 3, 4];
    val slice = array[..];
"""


def traps(name="traps.txt"):
    """Lines of traps.txt: `code => message`. The code runs after TRAP_START."""
    for number, line in enumerate((TESTS / name).read_text().splitlines(), 1):
        if line and not line.startswith("#"):
            code, message = line.rsplit(" => ", 1) if " => " in line else (line.removesuffix(" =>"), "")
            yield number, code, message


# How a program ends after a trap: with a signal on Unix, with a code on Windows.
STOPPED = (3, 9, 0xC0000409) if system == "Windows" else (-6,)


def trap(code, message, mode):
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "trap.cru")
        with open(path, "w") as file:
            file.write(TRAP_START + "    " + code + '\n    _ = unsafe puts("went on");\n    return 0;\n}\n')
        output = os.path.join(folder, "trap.exe")
        built = crucio("build", "--mode", mode, "-o", output, path)
        if built.returncode != 0:
            return [built.stderr.strip()]
        result = subprocess.run([*runner, output], capture_output=True, text=True, timeout=60)
    said = re.sub(r"qemu: .*\n", "", result.stderr)
    if not re.fullmatch(r".*trap\.cru:9:\d+: trap: " + re.escape(message) + r"\n", said):
        return [f"printed '{result.stdout.strip()}{result.stderr.strip()}'"]
    return [] if result.returncode in STOPPED and not result.stdout else [f"stopped with {result.returncode}"]


MEMORY_START = """import std.memory;
import std.collections;
int32 main() {
    val allocator = memory.defaultAllocator();
    unsafe {
        val items = memory.allocateItems<int32>(allocator, 4);
        """


def memory(code, message):
    """A line of memory.txt. See there."""
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "trap.cru")
        with open(path, "w") as file:
            file.write(MEMORY_START + code + "\n    }\n    return 0;\n}\n")
        output = os.path.join(folder, "memory.exe")
        built = crucio("build", "-o", output, path)
        if built.returncode != 0:
            return [built.stderr.strip()]
        result = subprocess.run([*runner, output], capture_output=True, text=True, timeout=60)
    said = re.sub(r"^.*trap\.cru:\d+:\d+", "trap.cru", result.stderr.partition("\n")[0])
    is_normal = message.startswith("at the end:")
    if said != message.removeprefix("at the end:").strip():
        return [f"printed '{result.stderr.strip()}'"]
    return [] if (result.returncode == 0 if is_normal else result.returncode in STOPPED) else [f"stopped with {result.returncode}"]


LIBRARIES = TESTS / "libraries"


def test_blocks(mode):
    """A file with tests, of which some fail in every possible way."""
    path = str(LIBRARIES / "testBlocks.cru")
    result = crucio("test", "--mode", mode, path)
    said = result.stderr.replace(path, "file").replace(os.path.dirname(path) + os.sep, "")
    expected = """file:15:27: expected add(2, 2) == 5
    left:  4
    right: 5
file:16:5: expected "a" == "b"
    left:  a
    right: b
file:18:5: expected x
file:19:5: expected add(1, 1) == 2 && x
file:11:43: expected add(a, b) == c
    left:  3
    right: 2
failed: add is wrong

file:11:43: expected add(a, b) == c
    left:  0
    right: 1
the test ended with the error Problem.Worse
failed: error

"""
    problems = []
    if not said.startswith(expected):
        problems.append(f"printed {said}")
    is_debug = mode == "debug"
    for text, is_wanted in (("the test stopped the program", True), ("did not release all of its memory: 1 allocations", is_debug)):
        if (text in said) != is_wanted:
            problems.append(f"'{text}' is {'missing' if is_wanted else 'too much'}: {said}")
    wanted = f"7 tests, {4 if is_debug else 3} failed"
    if result.stdout.strip() != wanted or result.returncode != 1:
        problems.append(f"{result.stdout.strip()!r} and exit code {result.returncode} instead of {wanted!r}")
    for name, output, code in (("works", "1 test, 0 failed", 0), ("after", "1 test, 0 failed", 0), ("nothing", "0 tests, 0 failed", 1)):
        result = crucio("test", "--mode", mode, path, name)
        if result.stdout.strip() != output or result.returncode != code:
            problems.append(f"{name}: {result.stdout.strip()!r} and exit code {result.returncode}, {result.stderr}")
    if os.name != "nt" and not runner:  # `env` runs a program just as an emulator does.
        result = crucio("test", "--mode", mode, "--runner", "env", path, "works")
        if result.stdout.strip() != "1 test, 0 failed":
            problems.append(f"with a runner: {result.stdout.strip()!r}, {result.stderr}")
    if crucio("run", "--mode", mode, path).stdout.strip() != "main":
        problems.append("the program itself does not run")
    return problems


def processes(mode):
    """A program that starts itself, with arguments that are hard to pass on."""
    with tempfile.TemporaryDirectory() as folder:
        output = os.path.join(folder, "processes.exe")
        built = crucio("build", "--mode", mode, "-o", output, str(LIBRARIES / "processes.cru"))
        if built.returncode != 0:
            return [built.stderr.strip()]
        result = subprocess.run([*runner, output, output], input="one\r\n\n".encode() + b"x" * 9000 + b"\nlast", capture_output=True,
                                env={**os.environ, "CRUCIO_TEST": "vä lue"}, timeout=60, cwd=folder)
    expected = 'ready\n<one>\n<two>\n9\nnot found\nstarted\nready\n137\n7 [a b][][q"\\][\\\\"x" y\\][hé 😀][*](one)()(' + "x" * 9000 + ")(last)\nnot found\nvä lue\n"
    printed = result.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
    if printed != expected or result.returncode != 5 or result.stderr:
        return [f"exit code {result.returncode}, printed {printed.replace('x' * 9000, '...')!r} {result.stderr!r}"]
    return []


def library(kind, mode):
    """Builds shapes.cru as a library, and a program that uses it from C and C++."""
    system = "Windows" if os.name == "nt" else platform.system()
    name = {"static-library": {"Windows": "shapes.lib"}.get(system, "libshapes.a"),
            "shared-library": {"Windows": "shapes.dll", "Darwin": "libshapes.dylib"}.get(system, "libshapes.so")}[kind]
    with tempfile.TemporaryDirectory() as folder:
        output = os.path.join(folder, name)
        built = crucio("build", "--mode", mode, "--kind", kind, "-o", output, LIBRARIES / "shapes.cru", LIBRARIES / "helper.c")
        if built.returncode or built.stderr:
            return [built.stderr.strip()]
        linked = os.path.join(folder, "shapes.lib") if system == "Windows" else output
        program = os.path.join(folder, "useShapes.exe")
        built = crucio("build", "--mode", mode, f"-I{folder}", f"-I{LIBRARIES}", "-o", program, LIBRARIES / "useShapes.cru",
                       LIBRARIES / "shapesTest.c", LIBRARIES / "shapesTest.cpp", linked)
        if built.returncode or built.stderr:
            return [built.stderr.strip()]
        # Windows finds the library next to the program.
        paths = {"LD_LIBRARY_PATH": folder, "DYLD_LIBRARY_PATH": folder}
        result = subprocess.run([program], capture_output=True, text=True, timeout=60, env={**os.environ, **paths})
        problems = [] if result.stdout.split() == ["0", "0", "101"] and result.returncode == 0 else \
            [f"stopped with {result.returncode}, printed '{result.stdout}{result.stderr}'"]
        if kind == "shared-library":
            built = crucio("build", "-o", program, LIBRARIES / "useHidden.cru", linked)
            if built.returncode != 1 or "shapesHidden" not in built.stderr:
                problems.append("a function without 'pub' can be used from outside")
    return problems


def bare(mode):
    """Builds a program without an operating system. It asks Linux for its output."""
    processor = {"x86_64": "x86_64", "aarch64": "aarch64", "arm64": "aarch64"}.get(platform.machine().lower(), "x86_64")
    with tempfile.TemporaryDirectory() as folder:
        output = os.path.join(folder, "program")
        built = crucio("build", "--mode", mode, "--target", f"{processor}-none", "--linker-script", TESTS / "bare/memory.ld",
                       "-o", output, TESTS / "bare/program.cru")
        if built.returncode or built.stderr:
            return [built.stderr.strip()]
        if platform.system() != "Linux":
            return []
        result = subprocess.run([output], capture_output=True, text=True, timeout=60)
    lines = ["started", "12", "42", "5", "20", "0", "7", str(1 << 100), "index is out of range at 83"]
    return [] if result.stdout.splitlines() == lines and result.returncode == 3 else \
        [f"stopped with {result.returncode}, printed '{result.stdout}{result.stderr}'"]


SEEN = """point = {x = 4, y = 2.5}
numbers = {pointer = 0x length = 3}
text = {pointer = 0x "hello", length = 5}
shape = {variant = Square, Circle = {value0 = }, Square = {value0 = 3, value1 = 4}}
maybe = {value = 6, isPresent = true}
color = Green
array = {7, 8, 9}
either = {whole = 258,
result = {value = 0, error = Bad, hasFailed = true}
row = {1, 2, 3, 4}
total = 123
$1 = {number = 2, next = 0x0}
$2 = 4
$3 = {20, 30}
#1  debugged.main () at debugged.cru:39"""


def debugger():
    """What GDB shows of a program, where it is installed."""
    if platform.system() != "Linux" or shutil.which("gdb") is None:
        return []
    with tempfile.TemporaryDirectory() as folder:
        output = os.path.join(folder, "program")
        built = crucio("build", "-o", output, LIBRARIES / "debugged.cru")
        if built.returncode or built.stderr:
            return [built.stderr.strip()]
        commands = ["set width 0", "break debugged.cru:30", "run", "info args", "info locals", "print *node->next", "print counter",
                    "print numbers.pointer[1]@2", "backtrace"]
        shown = subprocess.run(["gdb", "-nx", "-batch", *(part for each in commands for part in ("-ex", each)), output],
                               capture_output=True, text=True, timeout=60).stdout
    # Addresses and memory that was never set differ each time.
    plain = re.sub(r"0x[0-9a-f]{3,}( in|,)?", "0x" , shown).replace("#1  0x ", "#1  ")
    plain = re.sub(r"Circle = \{value0 = [^}]*\}", "Circle = {value0 = }", plain)
    return [f"does not show '{line}', but\n{shown}" for line in SEEN.splitlines() if line not in plain][:1]


def header():
    """The C header of names.cru must be names.h, and C and C++ must understand it."""
    with tempfile.TemporaryDirectory() as folder:
        made = os.path.join(folder, "made.h")
        built = crucio("build", "--kind", "static-library", "-o", os.path.join(folder, "names.a"), "--header", made,
                       LIBRARIES / "names.cru")
        if built.returncode or built.stderr:
            return [built.stderr.strip()]
        text = pathlib.Path(made).read_text().replace("CRUCIO_MADE_H", "CRUCIO_NAMES_H")
        problems = [] if text == (LIBRARIES / "names.h").read_text() else [f"the header is different:\n{text}"]
        sources = [os.path.join(folder, name) for name in ("c.c", "cpp.cpp")]
        for source in sources:
            pathlib.Path(source).write_text('#include "made.h"\n')
        main = os.path.join(folder, "main.cru")
        pathlib.Path(main).write_text("int32 main() { return 0; }")
        built = crucio("run", *sources, main)
        if built.returncode or built.stderr:
            problems.append(built.stderr.strip())
        empty = crucio("build", "--kind", "static-library", "-o", os.path.join(folder, "empty.a"), main)
        if empty.returncode != 1 or "this library would be empty" not in empty.stderr:
            problems.append("a library without functions for C is not an error")
    return problems


def races(mode):
    """`--find-races` reports a race, and nothing in a program that has none."""
    problems = []
    for name, has_race in (("races/race.cru", True), ("programs/threads.cru", False)):
        with tempfile.TemporaryDirectory() as folder:
            program = os.path.join(folder, "program")
            result = crucio("build", "--find-races", "--mode", mode, "-o", program, TESTS / name)
            if result.returncode != 0:
                return [result.stderr]
            # The library needs addresses that are not too random.
            result = subprocess.run(["setarch", "-R", program], capture_output=True, text=True, timeout=60)
        if ("data race" in result.stderr) != has_race or (has_race and "race.cru" not in result.stderr):
            problems.append(f"{name}: stopped with {result.returncode} and printed {result.stderr}")
    return problems


def main():
    jobs = {}
    if options:
        # Makes the libraries for all others, which would all do that at once.
        with tempfile.TemporaryDirectory() as folder:
            first = subprocess.run([compiler, "build", *options, "-o", os.path.join(folder, "first"), str(TESTS / "programs/basics.cru")],
                                   capture_output=True, text=True, timeout=600)
        if first.returncode != 0:
            print(f"the first build failed with {first.returncode}: {first.stderr[-5000:]}")
            return 1
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for path in sorted((TESTS / "programs").glob("*.cru")):
            text = path.read_text()
            if f"// not on: {system}" in text or (options and re.search(r"sources: .*\.cpp", text)):
                continue
            for mode in MODES:
                jobs[f"programs/{path.name} ({mode})"] = (program, path, mode)
        for path in sorted((TESTS / "errors").glob("*.cru")):
            jobs[f"errors/{path.name}"] = (errors, path)
        for number, code, message in traps():
            for mode in MODES[:2]:
                jobs[f"traps.txt:{number} ({mode}): {code}"] = (trap, code, message, mode)
        for mode in MODES:
            if not runner:  # The system could not start a program for another one.
                jobs[f"processes ({mode})"] = (processes, mode)
            jobs[f"test blocks ({mode})"] = (test_blocks, mode)
        for number, code, message in traps("memory.txt"):
            jobs[f"memory.txt:{number}: {code}"] = (memory, code, message)
        if not options:
            for kind in ("static-library", "shared-library"):
                for mode in MODES:
                    jobs[f"libraries ({kind}, {mode})"] = (library, kind, mode)
            for mode in MODES[:2]:
                jobs[f"without a system ({mode})"] = (bare, mode)
            jobs["debugger"] = (debugger,)
            if system == "Linux" and glob.glob("/usr/lib/gcc/*/*/libtsan.so"):
                for mode in MODES[:2]:
                    jobs[f"races ({mode})"] = (races, mode)
            jobs["libraries (header)"] = (header,)
        chosen = {name: pool.submit(*job) for name, job in jobs.items() if wanted in name}
        failed = 0
        for name, job in chosen.items():
            try:
                found = job.result()
            except subprocess.TimeoutExpired as late:
                found = [f"took too long and printed {late.stdout} {late.stderr}"]
            for problem in found:
                print(f"{name}: {problem}")
            failed += bool(found)
    print(f"{len(chosen)} tests, {failed} failed")
    return failed != 0 or not chosen


if __name__ == "__main__":
    sys.exit(main())
