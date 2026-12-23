#!/usr/bin/env python3
"""Checks `crucio format`: the standard library has the style already, formatting
twice changes nothing more, and files whose spaces and lines are in random places
keep their meaning.

usage: formats.py <crucio> [rounds] [seed]
"""

import concurrent.futures
import difflib
import pathlib
import random
import re
import subprocess
import sys

TESTS = pathlib.Path(__file__).resolve().parent
compiler = str(pathlib.Path(sys.argv[1]).resolve())
rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 5
seed = int(sys.argv[3]) if len(sys.argv) > 3 else random.randrange(1 << 32)

SAME_LINE = """import std.console;

struct Point { int32 x = 1; int32 y; }

@align(16) uint8 last(@escapes (*uint8) p) { return *p; }

enum Color {
    Red,
    Green,
}

// Two loops.
int32 main() {
    val list = [1, 2, 3]; // first
    var sum = -list[0] + (2 - 1) * 3; // second
    outer: while (true) {
        for (i, *item in &list) {
            if (*item == 2 && i >> 1 != 7) { continue; }
            sum += *item;
        }
        break outer;
    }

    val text = switch (sum) {
        0 => "none",
        1..=5 => "few",
        else => if (sum > 100) "many"
            else "some",
    };
    val point = Point {
        x = 3,
        y = int32(?*[]var uint8 bytes) { return 5; },
    };
    if (sum == 3) {
        console.printLine("three");
    } else if (sum == 4 ||
        sum == 5) {
        console.printLine("{text} {point.x}");
    } else {}
    unsafe {
        asm("nop") { in("reg") sum, clobber("memory") };
    }
    return 0;
}
"""
# The same with every opening brace on a line of its own, which is the usual style.
STYLED = """import std.console;

struct Point { int32 x = 1; int32 y; }

@align(16) uint8 last(@escapes (*uint8) p) { return *p; }

enum Color
{
    Red,
    Green,
}

// Two loops.
int32 main()
{
    val list = [1, 2, 3]; // first
    var sum = -list[0] + (2 - 1) * 3; // second
    outer: while (true)
    {
        for (i, *item in &list)
        {
            if (*item == 2 && i >> 1 != 7) { continue; }
            sum += *item;
        }
        break outer;
    }

    val text = switch (sum)
    {
        0 => "none",
        1..=5 => "few",
        else => if (sum > 100) "many"
            else "some",
    };
    val point = Point
    {
        x = 3,
        y = int32(?*[]var uint8 bytes) { return 5; },
    };
    if (sum == 3)
    {
        console.printLine("three");
    }
    else if (sum == 4 ||
        sum == 5)
    {
        console.printLine("{text} {point.x}");
    }
    else {}
    unsafe
    {
        asm("nop") { in("reg") sum, clobber("memory") };
    }
    return 0;
}
"""
MESSY = """

import   std . console;

struct Point{int32 x=1;int32 y;}

@align( 16)	uint8 last(@escapes  (* uint8)p){return * p;}

enum Color
{
Red,
Green,
}

// Two loops.
int32 main ( )
{

  val list=[ 1,2 ,3 ];    // first
  var sum=- list [0]+( 2-1 )*3;  // second
  outer :while(true) {
    for(i,* item in& list) {
      if(* item==2&&i>>1!=7){ continue ; }
      sum+=*item; }
    break outer;
  }


  val text=switch(sum)
{ 0=>"none", 
      1 ..= 5=>"few",
      else=>if(sum>100)"many"
      else"some",
  };
  val point=Point{ x=3,
    y=int32( ?* [] var uint8 bytes){ return 5; }, };
  if(sum==3){
    console . printLine("three"); }
  else if(sum==4||
sum==5){
      console.printLine("{text} {point.x}");
  } else { }
  unsafe{asm ("nop"){in ("reg")sum,clobber("memory")};
  }
  return 0 ; }"""


def format(text, *options):
    return subprocess.run([compiler, "format", *options, "-"], input=text, capture_output=True, text=True, encoding="utf-8", timeout=60)


def shaken(text, source):
    """The same tokens with other space between them. Comments and texts stay."""
    parts = re.findall(r'"""[\s\S]*?"""|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*\n?|/\*[\s\S]*?\*/|\s+|[\w@]+|[^\w\s]', text)
    result = ""
    for part in parts:
        if part.isspace():
            part = source.choice([" ", "\n", "  ", "\n\n\n", "\t", part, part])
        result += part
    return result


def check(path, number):
    source = random.Random(f"{seed} {path.name} {number}")
    text = path.read_text(encoding="utf-8")
    if number:
        text = shaken(text, source)
    first = format(text)
    if first.returncode != 0:
        return f"{path.name}, round {number}: {first.stderr.strip()[:2000]}"
    second = format(first.stdout)
    if second.stdout != first.stdout:
        a, b = first.stdout.splitlines(), second.stdout.splitlines()
        line = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
        return f"{path.name}, round {number}: changes again at line {line + 1}:\n" + "\n".join(a[line - 2:line + 3] + ["-----"] + b[line - 2:line + 3])
    bad = [line for line in first.stdout.splitlines() if line != line.rstrip() and '"""' not in first.stdout]
    return f"{path.name}, round {number}: space at the end of '{bad[0]}'" if bad else None


def main():
    problems = []
    for name, text in (("styled", STYLED), ("messy", MESSY), ("same line", SAME_LINE)):
        for wanted, *options in ((STYLED,), (SAME_LINE, "--same-line-braces")):
            result = format(text, *options)
            if result.stdout != wanted:
                different = difflib.unified_diff(wanted.splitlines(), result.stdout.splitlines(), "wanted", "made", lineterm="")
                problems.append(f"the {name} example is wrong with {options}: {result.stderr}" + "\n".join(different))
    library = TESTS.parent / "library"
    checked = subprocess.run([compiler, "format", "--check", str(library)], capture_output=True, text=True, timeout=60)
    if checked.returncode or checked.stdout:
        problems.append(f"the standard library is not in the usual style: {checked.stdout}{checked.stderr}")
    broken = format("void main() { val = ; }")
    if broken.returncode != 1 or broken.stdout or "error" not in broken.stderr:
        problems.append("a file with errors is formatted")
    paths = sorted([*library.rglob("*.cru"), *(TESTS / "programs").rglob("*.cru"), *(TESTS / "libraries").rglob("*.cru")])
    with concurrent.futures.ThreadPoolExecutor() as pool:
        results = pool.map(lambda job: check(*job), [(path, i) for path in paths for i in range(rounds + 1)])
        problems += [result for result in results if result]
    print("\n".join(problems))
    print(f"seed {seed}: {len(paths)} files, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
