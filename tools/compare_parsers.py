#!/usr/bin/env python3
"""Check that the compiler's parser and docs/grammar.lark accept the same code.

  python tools/compare_parsers.py build/parserTests [count] [seed]

Makes `count` small changes to the test statements and declarations, asks both parsers about
each, and prints every disagreement.
"""
import multiprocessing
import random
import re
import subprocess
import sys

from lark.exceptions import LarkError

from check_grammar import PARSER, cases

TOKEN = re.compile(r'"""(?:.*?)"""|"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|@\w+|\d[\w.]*|\w+'
                   r'|\.\.\.|\.\.=|<<=|[-+*]%=?|=>|&&|\|\||\?\?|<<|\.\.|[-+*/%&|^=!<>]=|\S')


def mutate(line: str, pool: list[str], rng: random.Random) -> str:
    tokens = TOKEN.findall(line)
    for _ in range(rng.choice([1, 1, 1, 2])):
        if not tokens:
            break
        at = rng.randrange(len(tokens))
        action = rng.randrange(5)
        if action == 0:
            del tokens[at]
        elif action == 1:
            tokens.insert(at, rng.choice(pool))
        elif action == 2:
            tokens[at] = rng.choice(pool)
        elif action == 3:
            other = rng.randrange(len(tokens))
            tokens[at], tokens[other] = tokens[other], tokens[at]
        else:
            end = min(len(tokens), at + rng.randrange(1, 5))
            tokens[at:at] = tokens[at:end]
    return " ".join(tokens)


def grammar_accepts(case: tuple[str, str]) -> bool:
    start, line = case
    try:
        PARSER.parse(line, start=start)
        return True
    except LarkError:
        return False


def compare(start: str, base: list[str], count: int, rng: random.Random) -> int:
    pool = sorted({token for line in base for token in TOKEN.findall(line)})
    lines = sorted({mutate(rng.choice(base), pool, rng) for _ in range(count)})
    with multiprocessing.Pool() as workers:
        grammar = workers.map(grammar_accepts, [(start, line) for line in lines], chunksize=50)
    output = subprocess.run([sys.argv[1], "--verdicts", start], input="\n".join(lines) + "\n",
                            capture_output=True, text=True, check=True).stdout
    compiler = [verdict == "1" for verdict in output.split()]
    assert len(compiler) == len(lines)
    different = [(l, g) for l, g, c in zip(lines, grammar, compiler) if g != c]
    for line, accepted in different:
        print(f"only the {'grammar' if accepted else 'compiler'} accepts: {line}")
    kind = "declarations" if start == "start" else "statements"
    print(f"{len(lines)} {kind}, {sum(grammar)} valid, {len(different)} disagreements")
    return len(different)


def main() -> int:
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 4000
    rng = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
    different = compare("statements", cases("accept.txt") + cases("reject.txt"), count // 2, rng)
    different += compare("start", cases("declarations.txt"), count // 2, rng)
    return 1 if different else 0


if __name__ == "__main__":
    sys.exit(main())
