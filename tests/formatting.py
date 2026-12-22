#!/usr/bin/env python3
"""Compares the text of numbers in compiled programs with exact arithmetic in
Python, for every type, in all build modes, and while compiling.

usage: formatting.py <crucio> [numbers per type] [seed]
"""

import concurrent.futures
import os
import pathlib
import random
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction

compiler = str(pathlib.Path(sys.argv[1]).resolve())
count = int(sys.argv[2]) if len(sys.argv) > 2 else 400
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)

# The size, the bits of the fraction, and the exponent of the smallest number.
REALS = {"float16": (16, 10, -24), "float32": (32, 23, -149), "float64": (64, 52, -1074)}
WHOLE = [f"{sign}int{bits}" for sign in ("", "u") for bits in (8, 16, 32, 64, 128)] + ["usize", "isize"]


def exact(bits, name):
    """The value as mantissa * 2**exponent, or None if it is not a number."""
    size, fraction, smallest = REALS[name]
    exponent = bits >> fraction & (1 << (size - 1 - fraction)) - 1
    mantissa = bits & (1 << fraction) - 1
    if exponent == (1 << (size - 1 - fraction)) - 1:
        return None
    return (mantissa, smallest) if exponent == 0 else (mantissa | 1 << fraction, smallest + exponent - 1)


def shortest(mantissa, exponent, name):
    """The fewest digits that lie closer to the number than to its neighbours,
    and the power of ten of the first one."""
    if mantissa == 0:
        return "0", 0
    _, fraction, smallest = REALS[name]
    value = mantissa * Fraction(2) ** exponent
    step = Fraction(2) ** exponent
    isEdge = mantissa == 1 << fraction and exponent > smallest
    low, high = value - step / (4 if isEdge else 2), value + step / 2
    isInside = (lambda x: low <= x <= high) if mantissa % 2 == 0 else (lambda x: low < x < high)
    power = len(str(value.numerator)) - len(str(value.denominator))
    while Fraction(10) ** power > value:
        power -= 1
    while Fraction(10) ** (power + 1) <= value:
        power += 1
    for length in range(1, 20):
        unit = Fraction(10) ** (power - length + 1)
        lower = value // unit
        found = [n for n in (lower, lower + 1) if isInside(n * unit)]
        if found:
            best = min(found, key=lambda n: (abs(n * unit - value), n % 2))
            digits = str(best)
            return digits.rstrip("0"), power + len(digits) - length
    raise AssertionError


def rounded(value, power):
    """value / 10**power as a whole number; a half goes to the even one."""
    return round(value / Fraction(10) ** power)


def realText(bits, name, options):
    size = REALS[name][0]
    sign = "-" if bits >> (size - 1) else ""
    parts = exact(bits, name)
    precision = int(options.split(".")[1].rstrip("e")) if "." in options else None
    if parts is None:
        text = "nan" if bits & (1 << REALS[name][1]) - 1 else sign + "inf"
    else:
        value = parts[0] * Fraction(2) ** parts[1]
        digits, power = shortest(*parts, name)
        isScientific = options.endswith("e") or (precision is None and value != 0 and not -4 <= power < 16)
        if isScientific:
            if precision is not None and value != 0:
                power = 0
                while Fraction(10) ** power > value:
                    power -= 1
                while Fraction(10) ** (power + 1) <= value:
                    power += 1
                digits = str(rounded(value, power - precision))
                power += len(digits) - precision - 1
                digits = digits[:precision + 1]
            elif precision is not None:
                digits = "0" * (precision + 1)
            text = digits[0] + ("." + digits[1:] if len(digits) > 1 else "") + f"e{power:+03}"
        else:
            if precision is None:
                places = max(len(digits) - power - 1, 1) if value else 1
                number = int(digits) * 10 ** max(places - (len(digits) - power - 1), 0) if value else 0
            else:
                places, number = precision, rounded(value, -precision)
            plain = str(number).rjust(places + 1, "0")
            text = plain[:len(plain) - places] + ("." + plain[len(plain) - places:] if places else "")
        text = sign + text
    return pad(text, options)


def pad(text, options, usual=">"):
    side = options[0] if options[:1] in ("<", "^", ">") else usual
    width = options.lstrip("<^>").split(".")[0].rstrip("xbe")
    return format(text, f"{side}{width or 0}")


def pickReal(source, name):
    size, fraction, _ = REALS[name]
    kind = source.randrange(6)
    if kind == 0:
        return source.getrandbits(size)
    if kind == 1:  # At a power of two, where the neighbours are not equally far away.
        return source.randrange(1 << (size - 1 - fraction)) << fraction
    if kind == 2:  # Next to one.
        return max((source.randrange(1 << (size - 1 - fraction)) << fraction) + source.choice([-1, 1]), 0)
    if kind == 3:  # Very small.
        return source.getrandbits(source.randint(1, fraction))
    # A number with few digits, or with a half at the end.
    exponent = source.randint(-8, 4 if size == 16 else 20)
    value = float(Fraction(source.randint(1, 10 ** source.randint(1, 5))) * Fraction(10) ** exponent) if kind == 4 \
        else source.randint(1, 999) / 2 ** source.randint(0, 9)
    try:
        return int.from_bytes(struct.pack({16: "<e", 32: "<f", 64: "<d"}[size], value), "little")
    except OverflowError:
        return source.getrandbits(size)


def pickWhole(source, name):
    bits = 64 if name.endswith("size") else int(name.lstrip("uint"))
    low, high = (0, 2**bits - 1) if name[0] == "u" else (-(2 ** (bits - 1)), 2 ** (bits - 1) - 1)
    return source.choice([low, high, source.randint(low, high), source.getrandbits(source.randint(1, bits)) % (high + 1)])


def cases(source):
    """Yields a type, the options that are tried, its numbers and their texts."""
    for name in REALS:
        options = ["", "e", ".0", ".1", ".2", ".3e", ".0e", ">14", "<14.4", "^20.1e"]
        options += [f"{source.choice(['', '<', '^', '>'])}{source.choice(['', source.randint(1, 60)])}"
                    f".{source.choice([source.randint(0, 30), source.randint(0, 800)])}{source.choice(['', 'e'])}" for _ in range(3)]
        numbers = [pickReal(source, name) for _ in range(count)]
        texts = [[realText(bits, name, each) for each in options] for bits in numbers]
        yield name, options, numbers, texts
    for name in WHOLE:
        options = ["", "x", "b", ">12", "<12x", "^140b", str(source.randint(1, 50))]
        numbers = [pickWhole(source, name) for _ in range(count)]
        texts = [[pad(format(n, "x" if o.endswith("x") else "b" if o.endswith("b") else "d"), o) for o in options] for n in numbers]
        yield name, options, numbers, texts


def value(name):
    return f"unsafe bitCast<{name}>(number)" if name in REALS else "number"


def run(found, mode):
    lines, expected = ["import std.console;"], []
    for i, (name, options, numbers, texts) in enumerate(found):
        stored = f"uint{REALS[name][0]}" if name in REALS else name
        # The lowest number of a type cannot be written as one.
        items = ", ".join(f"{n + 1} - 1" if n < 0 else str(n) for n in numbers)
        lines.append(f"[{len(numbers)}]{stored} numbers{i} = [{items}];")
        text = "".join(f"{{value:{each}}}|" if each else "{value}|" for each in options)
        lines.append(f'void write{i}() {{ for (number in numbers{i}) {{ val value = {value(name)}; console.printLine("{text}"); }} }}')
        expected += [(name, number, "".join(each + "|" for each in row)) for number, row in zip(numbers, texts)]
    lines.append(f"int32 main() {{ {' '.join(f'write{i}();' for i in range(len(found)))} return 0; }}")
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "formatting.cru")
        pathlib.Path(path).write_text("\n".join(lines))
        output = os.path.join(folder, "program.exe")
        built = subprocess.run([compiler, "build", "--mode", mode, "-o", output, path], capture_output=True, text=True)
        if built.returncode:
            return [f"{mode}: does not build\n{built.stderr[:3000]}"]
        result = subprocess.run([output], capture_output=True, text=True)
    got = result.stdout.splitlines()
    problems = [f"{mode}: {name} {number}\n  expected {text}\n  got      {line}"
                for (name, number, text), line in zip(expected, got) if text != line]
    if result.returncode or len(got) != len(expected):
        problems.append(f"{mode}: stopped with {result.returncode} after {len(got)} of {len(expected)} lines\n{result.stderr[-500:]}")
    return problems


def compute(found):
    """Writes some of the numbers while compiling."""
    lines = ["import std.textBuffers;",
             "@stepLimit(1000000000) void check(Format written, string expected) { var buffer = ['\\0'; 1000]; "
             "if ((textBuffers.formatIntoBuffer(&var buffer[..], written) ?? \"?\") != expected) { val zero = 0; _ = 1 / zero; } }"]
    for name, options, numbers, texts in found:
        stored = f"uint{REALS[name][0]}" if name in REALS else name
        for number, row in list(zip(numbers, texts))[:12]:
            each = number % len(options)
            option = f":{options[each]}" if options[each] else ""
            literal = f"{number + 1} - 1" if number < 0 else str(number)
            lines.append(f'comptime {{ {stored} number = {literal}; val value = {value(name)}; check("{{value{option}}}", "{row[each]}"); }}')
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "formatting.cru")
        pathlib.Path(path).write_text("\n".join(lines))
        result = subprocess.run([compiler, "check", path], capture_output=True, text=True)
    return [f"while compiling: {result.stderr[:3000]}"] if result.returncode else []


def main():
    found = list(cases(random.Random(seed)))
    jobs = [(run, found, mode) for mode in ("debug", "release-safe", "release-fast")] + [(compute, found)]
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        problems = [problem for result in pool.map(lambda job: job[0](*job[1:]), jobs) for problem in result]
    for problem in problems[:10]:
        print(problem)
    total = sum(len(numbers) * len(options) for _, options, numbers, _ in found)
    print(f"{total} texts in 3 modes, some while compiling as well, {len(problems)} wrong, seed {seed}")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
