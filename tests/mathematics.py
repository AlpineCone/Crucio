#!/usr/bin/env python3
"""Compares std.mathematics and std.texts with Python.

Every case is computed when the program runs and while compiling. Numbers with
a fraction are read exactly, so the nearest one is found with fractions.

usage: mathematics.py <compiler> [cases for each kind] [seed]
"""

import concurrent.futures
import math
import os
import pathlib
import random
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction

compiler = str(pathlib.Path(sys.argv[1]).resolve())
count = int(sys.argv[2]) if len(sys.argv) > 2 else 60
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)
TYPES = [f"{sign}int{bits}" for sign in ("", "u") for bits in (8, 16, 32, 64, 128)] + ["usize", "isize"]

START = """
import std.console;
import std.collections;
import std.mathematics;
import std.texts;
string shown<I : Integer + Formattable>(?I value) { return if (value == null) "null" else textOf(value ?? 0); }
string textOf<I : Integer + Formattable>(I value) {
    var builder = texts.TextBuilder.create();
    builder.append("{value}");
    return builder.takeText();
}
string realText<R : Real>(string text) {
    val value = texts.readReal<R>(text) catch (e) {
        return switch (e) { .Empty => "empty", .WrongCharacter(position) => textOf(position), .TooLarge => "large" };
    };
    return textOf(unsafe bitCast<uint64>(cast<float64>(value)));
}
string integerText<I : Integer + Formattable>(string text, uint32 base) {
    val value = texts.readIntegerWithBase<I>(text, base) catch (e) {
        return switch (e) { .Empty => "empty", .WrongCharacter(position) => textOf(position), .TooLarge => "large" };
    };
    return textOf(value);
}
string joined<T : Iterable<string> + Copyable>(T parts) {
    var builder = texts.TextBuilder.create();
    var iterator = parts;
    for (part in &var iterator) { builder.append("[{part}]"); }
    return builder.takeText();
}
"""


def limits(name):
    bits = 64 if name.endswith("size") else int(name.lstrip("uint"))
    return (0, 2**bits - 1, bits) if name[0] == "u" else (-(2 ** (bits - 1)), 2 ** (bits - 1) - 1, bits)


def pick_integer(pick, name):
    low, high, bits = limits(name)
    near = pick.choice([low, high, 0, 1 << pick.randrange(bits)]) + pick.randint(-2, 2)
    value = pick.choice([near, pick.randint(low, high), pick.randint(-20, 20), pick.getrandbits(pick.randint(1, bits))])
    return min(max(value, low), high)


def quoted(text):
    return '"' + "".join(f"\\x{byte:02x}" if byte > 126 else {10: "\\n", 13: "\\r", 9: "\\t", 34: '\\"', 92: "\\\\"}.get(byte, chr(byte))
                         for byte in text.encode()) + '"'


def nearest(value, digits, lowest, highest):
    """The nearest number with that many binary digits, or None if it is too large."""
    if value == 0:
        return 0.0
    exponent = value.numerator.bit_length() - value.denominator.bit_length() - digits
    while value / Fraction(2) ** exponent >= 2**digits:
        exponent += 1
    while value / Fraction(2) ** exponent < 2 ** (digits - 1):
        exponent -= 1
    exponent = max(exponent, lowest)
    mantissa = round(value / Fraction(2) ** exponent)  # A half goes to the even one.
    if mantissa == 2**digits:
        mantissa //= 2
        exponent += 1
    return math.ldexp(mantissa, exponent) if exponent <= highest else None


REALS = {"float16": (11, -24, 5), "float32": (24, -149, 104), "float64": (53, -1074, 971)}


def pick_real(pick, name):
    """A decimal number, often in the middle between two of the type or near it."""
    digits, lowest, highest = REALS[name]
    if pick.random() < 0.6:
        mantissa = pick.randrange(2 ** (digits + 1))
        value = Fraction(mantissa) * Fraction(2) ** pick.choice([pick.randint(lowest - 1, highest), pick.randint(-60, 10), lowest - 1, highest])
        places = 0
        while value.denominator != 1:
            value *= 10
            places += 1
        text = str(value.numerator)
        if pick.random() < 0.5:
            text = str(value.numerator + pick.choice([-1, 1])) if value.numerator else "1"
            if pick.random() < 0.4:
                length = len(text)
                text += "0" * pick.randint(0, 30) + "1"
                places += len(text) - length
        return f"{text}e-{places}" if places else text
    text = str(pick.getrandbits(pick.choice([4, 20, 60, 100])))
    if pick.random() < 0.6:
        place = pick.randint(0, len(text))
        text = text[:place] + "." + text[place:]
    if pick.random() < 0.6:
        text += pick.choice("eE") + pick.choice(["", "+", "-"]) + str(pick.randint(0, pick.choice([5, 40, 330])))
    return text


def integer_cases(pick):
    for _ in range(count):
        name = pick.choice(TYPES)
        low, high, bits = limits(name)
        a, b = pick_integer(pick, name), pick_integer(pick, name)
        fits = lambda value: value if low <= value <= high else None
        other = pick.choice(TYPES)
        A, B = f"cast<{name}>({a})", f"cast<{name}>({b})"
        unsigned = a % 2**bits
        ones = bin(unsigned).count("1")
        leading = bits - unsigned.bit_length()
        trailing = bits if a == 0 else (unsigned & -unsigned).bit_length() - 1
        yield f"shown(mathematics.tryAdd({A}, {B}))", fits(a + b)
        yield f"shown(mathematics.trySubtract({A}, {B}))", fits(a - b)
        yield f"shown(mathematics.tryMultiply({A}, {B}))", fits(a * b)
        yield f"shown(mathematics.tryCast<{other}>({A}))", a if limits(other)[0] <= a <= limits(other)[1] else None
        yield f"textOf(mathematics.minimumOf({A}, {B}))", min(a, b)
        yield f"textOf(mathematics.maximumOf({A}, {B}))", max(a, b)
        yield f"textOf(mathematics.countOneBits({A}))", ones
        yield f"textOf(mathematics.countLeadingZeroBits({A}))", leading
        yield f"textOf(mathematics.countTrailingZeroBits({A}))", trailing
        if b != 0 and fits(a // b) is not None:
            yield f"textOf(mathematics.divideRoundingDown({A}, {B}))", a // b
            yield f"textOf(mathematics.remainderRoundingDown({A}, {B}))", a % b
        if fits(math.gcd(a, b)) is not None and not (low < 0 and (a == low or b == low)):
            yield f"textOf(mathematics.greatestCommonDivisor({A}, {B}))", math.gcd(a, b)
        power = pick.randrange(9)
        if all(fits(a**each) is not None for each in range(power + 1)):
            yield f"textOf(mathematics.integerPowerOf({A}, {power}))", a**power


def text_cases(pick):
    for _ in range(count):
        name = pick.choice(list(REALS))
        text = pick_real(pick, name)
        value = nearest(Fraction(text), *REALS[name])
        yield f"realText<{name}>({quoted(text)})", "large" if value is None else struct.unpack("<Q", struct.pack("<d", value))[0]

        name = pick.choice(TYPES)
        base = pick.choice([2, 8, 10, 16, 36, pick.randint(2, 36)])
        low, high, _ = limits(name)
        value = pick_integer(pick, name) + pick.choice([0, 0, 1, -1, 7])
        letters, rest = "", abs(value)
        while rest or not letters:
            letters = pick.choice("0123456789abcdefghijklmnopqrstuvwxyz"[rest % base] * 2 + "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[rest % base]) + letters
            rest //= base
        text = ("-" if value < 0 else pick.choice(["", "", "+", "-" if value == 0 else ""])) + letters
        expected = value if low <= value <= high else "large"
        if pick.random() < 0.2:
            place = pick.randint(0, len(text))
            text = text[:place] + pick.choice("_ .~") + text[place:]
            sign = 1 if place > 0 and text[0] in "+-" else 0
            expected = place if place >= sign else 0
        yield f"integerText<{name}>({quoted(text)}, {base})", expected

        words = "".join(pick.choice(["a", "b", ",", ", ", " ", "\n", "\r\n", "é", "\t"]) for _ in range(pick.randrange(12)))
        separator = pick.choice([",", ", ", "a", "ab", "é", "\n"])
        shown = lambda parts: "|".join(f"[{part}]" for part in parts).replace("|", "")
        yield f"joined(texts.split({quoted(words)}, {quoted(separator)}))", shown(words.split(separator))
        lines = words.split("\n")
        if lines[-1] == "":
            lines.pop()
            ended = True
        else:
            ended = False
        lines = [line[:-1] if line.endswith("\r") and (ended or i + 1 < len(lines)) else line for i, line in enumerate(lines)]
        yield f"joined(texts.splitLines({quoted(words)}))", shown(lines)
        yield f"joined(texts.splitWords({quoted(words)}))", shown(words.split())
        yield f"texts.trimSpaces({quoted(words)})", words.strip()
        data = words.encode()
        for function, place in (("positionOf", data.find(separator.encode())), ("lastPositionOf", data.rfind(separator.encode()))):
            yield f"shown(texts.{function}({quoted(words)}, {quoted(separator)}))", None if place < 0 else place


def check(job):
    kind, number, mode = job
    pick = random.Random(f"{seed} {kind} {number}")
    cases = list({"integers": integer_cases, "texts": text_cases}[kind](pick))
    code = START
    for i, (expression, _) in enumerate(cases):
        code += f"string case{i}() {{ return {expression}; }}\nstring early{i} = case{i}();\n"
    code += "int32 main() {\n"
    for i in range(len(cases)):
        code += f'    console.print("{{case{i}()}}\\0{{early{i}}}\\0");\n'
    code += "    return 0;\n}\n"
    with tempfile.TemporaryDirectory() as folder:
        path, output = os.path.join(folder, "cases.cru"), os.path.join(folder, "cases.exe")
        with open(path, "w", encoding="utf-8") as file:
            file.write(code)
        built = subprocess.run([compiler, "build", "--mode", mode, "-o", output, path], capture_output=True, text=True, encoding="utf-8")
        if built.returncode != 0:
            return len(cases), [f"{kind} {number} {mode}: {built.stderr[:1500]}"]
        result = subprocess.run([output], capture_output=True)
    values = result.stdout.decode("utf-8", "replace").split("\0")
    problems = []
    for i, (expression, expected) in enumerate(cases):
        wanted = "null" if expected is None else str(expected)
        for value in values[2 * i : 2 * i + 2] or ["nothing"]:
            if value != wanted:
                problems.append(f"{kind} {number} {mode}: {expression} is {value!r} instead of {wanted!r}")
    return len(cases), problems


jobs = [(kind, number, mode) for number, mode in enumerate(["debug", "release-fast"]) for kind in ("integers", "texts")]
with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
    results = list(pool.map(check, jobs))
problems = [problem for _, found in results for problem in found]
print("\n".join(problems[:20]))
print(f"{sum(cases for cases, _ in results)} cases, {len(problems)} problems, seed {seed}")
sys.exit(1 if problems else 0)
