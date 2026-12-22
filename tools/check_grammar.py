#!/usr/bin/env python3
"""Check docs/grammar.lark against the language reference and the test cases.

  pip install lark==1.3.1
  python tools/check_grammar.py

Every sample must parse in exactly one way, and every reject case must fail.
Samples in reference.md are fenced as ```crucio (declarations) or
```crucio-statements (code from inside a function).
"""
import re
import sys
from pathlib import Path

from lark import Lark
from lark.exceptions import LarkError

ROOT = Path(__file__).resolve().parent.parent
PARSER = Lark((ROOT / "docs/grammar.lark").read_text(), parser="earley", lexer="dynamic",
              ambiguity="explicit", start=["start", "statements"])
# These have two readings in the grammar, and reference.md gives the rule that
# picks one. The check demands that they stay the only kind.
KNOWN_AMBIGUOUS = ["f(a < b, c > (d));", "f(a < b, c > .d);"]


def readings(text: str, start: str) -> int:
    tree = PARSER.parse(text, start=start)
    return 2 if any(t.data == "_ambig" for t in tree.iter_subtrees()) else 1


def cases(name: str) -> list[str]:
    lines = (ROOT / "tests/grammar" / name).read_text().splitlines()
    return [l for l in lines if l.strip() and not l.startswith("//")]


def main() -> int:
    failures = []

    def expect(label: str, text: str, start: str, wanted: int) -> None:
        try:
            got, why = readings(text, start), ""
        except LarkError as error:
            got, why = 0, str(error).splitlines()[0]
        if got != wanted:
            failures.append(f"{label}: expected {wanted} readings, got {got} {why}\n{text}")

    accept, reject = cases("accept.txt"), cases("reject.txt")
    declarations = cases("declarations.txt")
    for text in accept:
        expect("accept", text, "statements", 1)
    for text in declarations:
        expect("declaration", text, "start", 1)
    for text in reject:
        expect("reject", text, "statements", 0)
    for text in KNOWN_AMBIGUOUS:
        expect("known ambiguous", text, "statements", 2)

    reference = (ROOT / "docs/reference.md").read_text()
    samples = list(re.finditer(r"```(crucio(?:-statements)?)\n(.*?)```", reference, re.S))
    for match in samples:
        line = reference.count("\n", 0, match.start()) + 1
        start = "start" if match[1] == "crucio" else "statements"
        expect(f"reference.md:{line}", match[2], start, 1)

    for failure in failures:
        print(failure, end="\n\n")
    print(f"{len(accept) + len(declarations)} accept, {len(reject)} reject and {len(samples)} reference samples, "
          f"{len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
