"""Compiles and runs every sample in the guides, and compares what they print.

usage: python tests/guide.py <crucio> [--write] [names of files in docs]

How a sample is checked depends on the word after its fence:

    crucio             a file. It runs if it has a 'main', and its tests run if it has tests
    crucio-statements  the inside of a function, which only has to compile
    crucio-error       a file that must not compile
    crucio-fragment    is only shown

What a program prints, or the first error, stands in a block with the word 'text'
right after the sample. With --write, those blocks are brought up to date.
"""

import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
GUIDES = ["guide.md", "sdl3.md", "../README.md"]
SAMPLE = re.compile(r"^```(crucio(?:-statements|-error|-fragment)?)\n(.*?)^```\n(?:\n```text\n(.*?)^```\n)?", re.S | re.M)
MODULES = [path.stem for path in (ROOT / "library/std").glob("*.cru")]


def with_imports(code):
    """Samples may leave out the imports of the standard library, as the text says."""
    missing = [name for name in MODULES if re.search(rf"\b{name}\.[a-zA-Z]", code) and not re.search(rf"^import std\.{name}\b", code, re.M)]
    return "".join(f"import std.{name}; " for name in missing) + code  # On one line, to keep the numbers of the others.


def check(crucio, kind, code, wanted, folder):
    """Returns what the sample prints, and what is wrong with it or nothing."""
    if kind == "crucio-fragment":
        return wanted, None
    path = folder / "sample.cru"
    if kind == "crucio-statements":
        body = "".join("    " + line + "\n" if line else "\n" for line in code.splitlines())
        code = f"!void main()\n{{\n{body}}}\n"
    path.write_text(with_imports(code), encoding="utf-8")

    def run(*arguments):
        done = subprocess.run([crucio, *arguments], cwd=folder, stdin=subprocess.DEVNULL, capture_output=True, timeout=120, encoding="utf-8")
        return done.returncode, done.stdout, done.stderr.replace(str(folder) + os.sep, "")

    if kind == "crucio-error":
        exit_code, _, problems = run("check", path)
        first = problems.split("\nsample.cru:")[0].rstrip("\n") + "\n"
        return first, None if exit_code == 1 and "error" in problems else "this should not compile"
    exit_code, _, problems = run("check", path)
    if exit_code != 0 or "error" in problems:
        return wanted, problems
    if kind == "crucio-statements":
        return wanted, None
    if re.search(r"^(pub )?(void|int32|!void) main\(", code, re.M):
        exit_code, output, problems = run("run", path)
        # A program that stops itself shows why.
        shown = output + "\n".join(line for line in problems.splitlines()[:1]) + ("\n" if problems.strip() else "")
        return shown, None if exit_code == 0 or ": trap: " in problems and wanted is not None else problems
    if re.search(r"^test ", code, re.M):
        exit_code, output, problems = run("test", path)
        return wanted, None if exit_code == 0 else output + problems
    return wanted, None


def main():
    arguments = [each for each in sys.argv[1:] if each != "--write"]
    crucio = pathlib.Path(arguments[0]).resolve()
    failures, count = 0, 0
    with tempfile.TemporaryDirectory() as temporary, concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        for name in arguments[1:] or GUIDES:
            guide = ROOT / "docs" / name
            text = guide.read_text(encoding="utf-8")
            samples = list(SAMPLE.finditer(text))
            started = []
            for i, sample in enumerate(samples):
                folder = pathlib.Path(temporary).resolve() / f"{guide.stem}{i}"
                folder.mkdir()
                started.append(pool.submit(check, crucio, sample[1], sample[2], sample[3], folder))
            written, position = "", 0
            for sample, result in zip(samples, started):
                count += 1
                shown, problem = result.result()
                line = text.count("\n", 0, sample.start()) + 1
                if problem is None and shown != sample[3] and (sample[3] is not None or shown):
                    if "--write" not in sys.argv:
                        problem = f"prints:\n{shown}\nand not:\n{sample[3]}"
                    elif sample[3] is not None:
                        written += text[position:sample.start(3)] + shown
                        position = sample.end(3)
                    else:
                        written += text[position:sample.end()] + f"\n```text\n{shown}```\n"
                        position = sample.end()
                if problem is not None:
                    failures += 1
                    print(f"docs/{name}:{line}: {problem}\n")
            if "--write" in sys.argv:
                guide.write_text(written + text[position:], encoding="utf-8")
    print(f"{count} samples, {failures} problems")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
