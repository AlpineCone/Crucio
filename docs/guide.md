# The Crucio guide

This guide teaches the whole language, from the first program to code without an operating system. It assumes that you have programmed before, in any language. If you know C or C++, the [table at the end](#29-coming-from-c-and-c) shows what is different.

For the exact rules, see the [language reference](reference.md). To use a graphics library, see [Using SDL3](sdl3.md).

Every sample here is compiled and run by the tests of the compiler, and the output below it is what it prints. Short samples leave out `void main()` and the imports of the standard library. A name such as `console.printLine` needs `import std.console;` at the top of the file.

## Contents

**The basics:**
[1. A first look](#1-a-first-look) ·
[2. Getting started](#2-getting-started) ·
[3. Variables and numbers](#3-variables-and-numbers) ·
[4. Text](#4-text) ·
[5. Decisions and loops](#5-decisions-and-loops) ·
[6. Functions](#6-functions) ·
[7. Arrays, slices and pointers](#7-arrays-slices-and-pointers) ·
[8. Values that may be missing](#8-values-that-may-be-missing)

**Your own types:**
[9. Structs](#9-structs) ·
[10. Enums](#10-enums) ·
[11. Errors](#11-errors) ·
[12. Cleaning up](#12-cleaning-up) ·
[13. Interfaces](#13-interfaces) ·
[14. Generic code](#14-generic-code) ·
[15. Functions as values](#15-functions-as-values)

**Larger programs:**
[16. Lists, maps and sets](#16-lists-maps-and-sets) ·
[17. Memory safety](#17-memory-safety) ·
[18. Modules and projects](#18-modules-and-projects) ·
[19. Tests and documentation](#19-tests-and-documentation) ·
[20. Files, programs, time and JSON](#20-files-programs-time-and-json) ·
[21. Threads](#21-threads)

**Advanced topics:**
[22. Code that runs while compiling](#22-code-that-runs-while-compiling) ·
[23. C and C++](#23-c-and-c) ·
[24. Vectors](#24-vectors) ·
[25. Memory by hand](#25-memory-by-hand) ·
[26. Building and shipping](#26-building-and-shipping) ·
[27. Close to the hardware](#27-close-to-the-hardware)

**Look it up:**
[28. Style](#28-style) ·
[29. Coming from C and C++](#29-coming-from-c-and-c)

---

## 1. A first look

Crucio is a small systems language. It compiles to fast machine code, has no garbage collector and no runtime to install, and uses C libraries directly. Compared with C, it finds many mistakes before the program runs, and it stops at most of the others instead of going on with wrong data.

```crucio
import std.collections;
import std.console;

enum Shape
{
    Circle(float64 radius),
    Rectangle(float64 width, float64 height),

    float64 area(*self)
    {
        return switch (*self)
        {
            .Circle(radius) => 3.14159 * radius * radius,
            .Rectangle(width, height) => width * height,
        };
    }
}

void main()
{
    var shapes = collections.List<Shape>.create();
    defer shapes.release();
    shapes.append(.Circle(2));
    shapes.append(.Rectangle(3, 4));

    for (shape in shapes.items())
    {
        console.printLine("The area is {shape.area():.2}.");
    }
}
```

```text
The area is 12.57.
The area is 12.00.
```

Some things to notice:

- A function starts with its result type, as in C: `float64 area(*self)`.
- `var` marks what can change. Everything else stays as it is.
- `defer` runs at the end of the block. If it were missing here, the program would not compile, because a list must be released.
- `switch` must cover every shape. When you add a third one, the compiler shows every `switch` that does not know it yet.
- Values stand directly in a text: `{shape.area():.2}` shows two digits after the point.

## 2. Getting started

### Installing

The [README](../README.md#getting-started) says where to download the compiler. It is one executable. Put it into a folder that is in your `PATH`, or keep it next to the IDE.

### One file

Save this as `hello.cru`:

```crucio
import std.console;

void main()
{
    console.printLine("Hello, world");
}
```

```text
Hello, world
```

`crucio run hello.cru` builds the program and starts it. `crucio build hello.cru` only builds it, and `crucio check hello.cru` only looks for errors, which is the fastest.

### A project

A program with more than one file, or with libraries, is a project:

```
crucio create game
cd game
crucio run
```

This makes `project.cru`, which describes the project, and `source/main.cru`, where the program starts. In the folder of a project no command needs the name of a file. [Chapter 18](#18-modules-and-projects) has the details.

### The IDE

The IDE opens projects, shows errors while you type, and builds and runs with the button at the top right. The mouse on a name explains it. Everything is in menus and buttons, and the keys in the menus are only a shorter way.

## 3. Variables and numbers

```crucio-statements
val name = "Ada";     // Cannot change. The type comes from the value.
var score = 10;       // Can change.
int32 level = 3;      // The same as 'val', with the type written.
var float64 speed = 0;

score += 5;
speed = 1.5;
console.printLine("{name}: level {level}, {score} points, speed {speed}");
```

A variable always has a value from the start. `val` and a type alone make one that cannot change, and this covers everything inside of it: the fields of a `val` struct and the elements of a `val` array cannot change either.

```crucio-error
void main()
{
    val lives = 3;
    lives = 2;
}
```

```text
sample.cru:4:5: error: cannot assign to this: 'lives' is immutable
  4 |     lives = 2;
    |     ^^^^^
    = help: declare it with 'var'
```

One name means one thing in a function. A variable cannot hide another one that is still visible.

### The types of numbers

| Kind | Types | Use them for |
| --- | --- | --- |
| Whole numbers | `int8` `int16` `int32` `int64` `int128` | `int32` is the usual one |
| Without a sign | `uint8` `uint16` `uint32` `uint64` `uint128` | Bytes, bits and formats of files |
| As wide as an address | `usize` `isize` | Lengths and positions |
| With a fraction | `float16` `float32` `float64` `float128` | `float64` is the usual one |

Numbers can be written in several ways:

```crucio-statements
val million = 1_000_000;
val color = 0xFF8800;
val bits = 0b1010_0001;
val tiny = 2.5e-3;
console.printLine("{million} {color} {bits} {tiny}");
```

A written number takes the type that is needed. `uint8 a = 200;` and `float32 b = 1;` both work, and `uint8 c = 300;` is an error.

### Converting

A number becomes a wider one by itself, because nothing can get lost. Everything else is written with `cast`:

```crucio
void main()
{
    int32 small = 1000;
    int64 large = small;                    // Always fits.
    val back = cast<int16>(large);          // Fits here, and the program checks that.
    val half = cast<float64>(small) / 3;
    val whole = cast<int32>(half);          // Without the fraction.
    val lowByte = truncate<uint8>(small);   // Keeps the lowest 8 bits.
    console.printLine("{back} {half:.3} {whole} {lowByte}");
}
```

```text
1000 333.333 333 232
```

If a value does not fit its new type, the program stops and says where.

### Calculating

`+` `-` `*` `/` and `%` work as in other languages. A result that does not fit stops the program, instead of silently becoming a wrong number:

```crucio
void main()
{
    var uint8 count = 250;
    for (_ in 0..10)
    {
        count += 1;
    }
    console.printLine("{count}");
}
```

```text
sample.cru:6:9: trap: result does not fit in uint8
```

This is called a *trap*. Where wrapping around is what you want, such as in a hash, say so with `+%`, `-%` and `*%`. Where you want to handle the case yourself, `std.mathematics` has functions that give `null`:

```crucio
void main()
{
    uint8 count = 250;
    console.printLine("{count +% 10}");
    val sum = mathematics.tryAdd(count, 10) ?? 255;
    console.printLine("{sum}");
}
```

```text
4
255
```

`&` `|` `^` `~` `<<` and `>>` work on bits. They bind tighter than comparisons, so `flags & mask == 0` means what it looks like. There is no `++`; write `count += 1`.

Conditions are joined with `&&` (and) and `||` (or), which look at the right side only when it matters. `!` turns a `bool` around. Only a `bool` can be a condition: write `count != 0`, not `count`.

## 4. Text

A `string` is a text in UTF-8. It cannot be changed, and it does not own its memory: it is only a view of letters that are somewhere else. Its length counts bytes.

```crucio
void main()
{
    val word = "naïve";
    console.printLine("{word} has {word.length} bytes");
    console.printLine("It starts with '{word[0]}', and ends with \"{word[4..]}\"");

    for (character in texts.charactersOf(word))
    {
        console.print("{character} ");
    }
    console.printLine("");
}
```

```text
naïve has 6 bytes
It starts with 'n', and ends with "ve"
n a ï v e 
```

`==` compares what two texts say. `\n`, `\t`, `\"`, `\\` and `\u{1F600}` are special characters. Between `"""` nothing is special, which is good for paths and patterns.

### Values in a text

Where a function wants a `Format`, such as `console.printLine`, braces in a text hold values. After a colon you can say how they look:

```crucio
void main()
{
    val item = "Coffee";
    val price = 3.5;
    val count = 12;
    console.printLine("{item} costs {price:.2}");
    console.printLine("[{item:10}] [{item:>10}] [{item:^10}]");
    console.printLine("{count:5} | {count:<5} | {count:x} | {count:b}");
    console.printLine("{price * cast<float64>(count):8.2}");
    console.printLine("Braces: {{ and }}");
}
```

```text
Coffee costs 3.50
[Coffee    ] [    Coffee] [  Coffee  ]
   12 | 12    | c | 1100
   42.00
Braces: { and }
```

| After the colon | Meaning |
| --- | --- |
| `<` `^` `>` | At the left, in the middle, at the right |
| a number | How many places to fill at least |
| `.2` | How many digits come after the point |
| `x`, `b` | Hexadecimal, binary |
| `e` | With an exponent |

The compiler reads these texts, so a wrong name or a wrong option is an error, and nothing is allocated.

### Building a text

`TextBuilder` is a text that grows. It owns its memory, so it has to be released:

```crucio
void main()
{
    var list = texts.TextBuilder.create();
    defer list.release();
    for (i in 1..=5)
    {
        list.append("{i * i}");
        if (i < 5)
        {
            list.append(", ");
        }
    }
    console.printLine("Squares: {list.text()}");
}
```

```text
Squares: 1, 4, 9, 16, 25
```

### Taking a text apart

`std.texts` has what is needed most. The parts that it returns are views of the same text, so this does not allocate either:

```crucio
void main()
{
    val settings = "width = 800\nheight = 600\n# A comment\n";
    for (line in texts.splitLines(settings))
    {
        val setting = texts.splitAtFirst(line, "=") ?? continue;
        val name = texts.trimSpaces(setting.before);
        val number = texts.readInteger<int32>(texts.trimSpaces(setting.after)) catch (_) 0;
        console.printLine("{name} is {number}");
    }
}
```

```text
width is 800
height is 600
```

## 5. Decisions and loops

### if

```crucio
void describe(int32 degrees)
{
    if (degrees < 0)
    {
        console.printLine("{degrees}: ice");
    }
    else if (degrees < 100)
    {
        console.printLine("{degrees}: water");
    }
    else
    {
        console.printLine("{degrees}: steam");
    }
}

void main()
{
    describe(-5);
    describe(20);
    val count = 1;
    val ending = if (count == 1) "" else "s";   // An 'if' can also be a value.
    console.printLine("{count} file{ending}");
}
```

```text
-5: ice
20: water
1 file
```

The braces are always there. An `if` that is a value has none, and always has an `else`.

### Loops

```crucio
void main()
{
    for (i in 0..3)             // 0, 1, 2
    {
        console.print("{i} ");
    }
    for (i in 1..=3)            // 1, 2, 3
    {
        console.print("{i} ");
    }
    console.printLine("");

    val names = ["Ada", "Grace", "Linus"];
    for (name in names)
    {
        console.print("{name} ");
    }
    for (i, name in names)      // With the position.
    {
        console.print("{i}={name} ");
    }
    console.printLine("");

    var remaining = 100;
    while (remaining > 10)
    {
        remaining /= 2;
    }
    console.printLine("{remaining}");
}
```

```text
0 1 2 1 2 3 
Ada Grace Linus 0=Ada 1=Grace 2=Linus 
6
```

To change the elements themselves, loop over pointers to them:

```crucio
void main()
{
    var prices = [10, 20, 30];
    for (*var price in &var prices)
    {
        *price += 1;
    }
    console.printLine("{prices[0]} {prices[1]} {prices[2]}");
}
```

```text
11 21 31
```

`break` leaves a loop and `continue` goes on with the next round. A loop with a name lets them reach an outer one:

```crucio
void main()
{
    val rows = [[1, 2, 3], [4, 0, 6], [7, 8, 9]];
    search: for (y, row in rows)
    {
        for (x, cell in row)
        {
            if (cell == 0)
            {
                console.printLine("Found at {x}, {y}");
                break search;
            }
        }
    }
}
```

```text
Found at 1, 1
```

### switch

```crucio
string sizeOfNumber(int32 number)
{
    return switch (number)
    {
        0 => "nothing",
        1, 2, 3 => "a few",
        4..=99 => "many",
        else => "a lot",
    };
}

void main()
{
    for (number in [0, 2, 50, 1000])
    {
        console.printLine("{number}: {sizeOfNumber(number)}");
    }
}
```

```text
0: nothing
2: a few
50: many
1000: a lot
```

`switch` works on numbers, characters, `bool`, strings and [enums](#10-enums). Nothing falls through to the next case, so there is no `break` to forget. Every possible value must have a case, or there must be an `else`. As a statement, a case can be a block:

```crucio-statements
val command = "help";
switch (command)
{
    "help", "?" =>
    {
        console.printLine("Commands: help, quit");
    }
    "quit" => return,
    else => console.printLine("What is {command}?"),
}
```

## 6. Functions

```crucio
int32 power(int32 base, int32 exponent = 2)
{
    var result = 1;
    for (_ in 0..exponent)
    {
        result *= base;
    }
    return result;
}

void main()
{
    console.printLine("{power(5)} {power(2, 10)}");
}
```

```text
25 1024
```

- The order of functions in a file does not matter.
- A parameter with a value after `=` can be left out. Those come last.
- Parameters cannot change. What a function gets is its own copy, though the compiler avoids the work of copying where nobody can tell.
- There is one function with each name. No overloading means that you always know which one is called.

The result of a call has to be used. When you do not need it, say so:

```crucio-statements
val numbers = [3, 1, 2];
_ = mathematics.maximumOf(numbers[0], numbers[1]);
```

### Changing what the caller has

A function that changes something takes a pointer to it. The caller writes `&var`, so both sides show what happens:

```crucio
void double(*var int32 number)
{
    *number *= 2;
}

void main()
{
    var count = 21;
    double(&var count);
    console.printLine("{count}");
}
```

```text
42
```

### Functions that do not return

`never` as the result means that a function does not come back, because it ends the program or loops forever. The compiler checks that, and knows that nothing after the call can run:

```crucio
never stop(string reason)
{
    console.printErrorLine("{reason}");
    processes.exitProgram(1);
}

int32 half(int32 number)
{
    if (number % 2 == 0)
    {
        return number / 2;
    }
    stop("This number is odd.");
}

test "half of a number"
{
    expect(half(10) == 5);
}
```

## 7. Arrays, slices and pointers

An **array** has a fixed length, which is a part of its type. It is a value: assigning it copies all elements.

```crucio
void main()
{
    [3]int32 first = [1, 2, 3];
    var second = first;
    second[0] = 100;
    var zeros = [0; 8];         // Eight times the same.
    zeros[7] = 1;
    console.printLine("{first[0]} {second[0]} {zeros.length} {first == second}");
}
```

```text
1 100 8 false
```

A **slice** `[]T` is a view of elements that are somewhere else: a pointer and a length. Functions usually take slices, so they work with arrays and lists of every length:

```crucio
int32 sumOf([]int32 numbers)
{
    var total = 0;
    for (number in numbers)
    {
        total += number;
    }
    return total;
}

void main()
{
    val numbers = [1, 2, 3, 4, 5];
    console.printLine("{sumOf(numbers[..])}");      // All of them.
    console.printLine("{sumOf(numbers[1..3])}");    // From 1, and before 3.
    console.printLine("{sumOf(numbers[3..])}");
    console.printLine("{sumOf([10, 20])}");
}
```

```text
15
5
9
30
```

A slice that can write is a `[]var T`, and comes from `&var`:

```crucio
void fillWith([]var int32 numbers, int32 value)
{
    for (*var number in numbers)
    {
        *number = value;
    }
}

void main()
{
    var numbers = [1, 2, 3, 4];
    fillWith(&var numbers[1..3], 9);
    console.printLine("{numbers[0]} {numbers[1]} {numbers[2]} {numbers[3]}");
}
```

```text
1 9 9 4
```

Every access is checked. This program stops, and shows where:

```crucio
void main()
{
    val numbers = [1, 2, 3];
    var index = 1;
    index *= 3;
    console.printLine("{numbers[index]}");
}
```

```text
sample.cru:6:33: trap: index is out of range
```

A **pointer** leads to one value. `*T` can read it, and `*var T` can also change it. `&x` and `&var x` make one, and `*p` is the value it leads to. Fields need no star: `p.name` works directly.

| Type | Read as |
| --- | --- |
| `*int32` | A pointer to an `int32` |
| `*var int32` | A pointer through which the `int32` can change |
| `[]string` | A slice of strings |
| `[4]*Node` | An array of four pointers to nodes |
| `?*Node` | A pointer to a node, or `null` |

Types are read from left to right, always. A pointer is never `null`, and it cannot outlive what it points to:

```crucio-error
*int32 broken()
{
    val number = 5;
    return &number;
}
```

```text
sample.cru:4:12: error: the result may point to 'number', which is gone when the function ends
  4 |     return &number;
    |            ^^^^^^^
```

[Chapter 17](#17-memory-safety) explains this check.

## 8. Values that may be missing

`?T` is a `T` or `null`. Nothing else can be `null`, so the compiler knows where to ask for a check:

```crucio
?usize positionOf([]string names, string wanted)
{
    for (i, name in names)
    {
        if (name == wanted)
        {
            return i;
        }
    }
    return null;
}

void main()
{
    val names = ["Ada", "Grace"];
    val found = positionOf(names[..], "Grace");
    if (found != null)
    {
        console.printLine("At {found}");        // Here it is a plain 'usize'.
    }
    val other = positionOf(names[..], "Linus") ?? 99;
    console.printLine("{other}");
}
```

```text
At 1
99
```

- After `if (found != null)`, or after `if (found == null) { return; }`, the variable has its plain type. This works for everything that cannot change in between, so copy a field or a `var` into a `val` first.
- `??` gives another value in place of `null`. On its right side can also stand `return`, `break`, `continue` or `fail`:

```crucio
void greet(?string name)
{
    val known = name ?? return;
    console.printLine("Hello, {known}");
}

void main()
{
    greet("Ada");
    greet(null);
}
```

```text
Hello, Ada
```

## 9. Structs

```crucio
struct Player
{
    string name;
    int32 health = 100;     // Used when a new player does not say.
    int32 level = 1;

    /// Starts at a higher level.
    Self experienced(string name)
    {
        return Self { name = name, level = 10 };
    }

    bool isAlive(*self)
    {
        return self.health > 0;
    }

    void hurt(*var self, int32 damage)
    {
        self.health = mathematics.maximumOf(self.health - damage, 0);
    }
}

void main()
{
    var player = Player { name = "Ada" };
    player.hurt(30);
    console.printLine("{player.name}: {player.health}, alive: {player.isAlive()}");

    val boss = Player.experienced("Dragon");
    console.printLine("{boss.name} has level {boss.level}");
}
```

```text
Ada: 70, alive: true
Dragon has level 10
```

What a method does with its value stands in its first parameter:

| First parameter | The method |
| --- | --- |
| `*self` | only reads |
| `*var self` | can change it, so the variable must be a `var` |
| `self` | takes the value, or a copy of it |
| none of them | belongs to the type, and is called as `Player.experienced(…)` |

Inside of a type, `Self` is another name for it.

- Structs are values. Assigning one copies all of its fields, and `==` compares them.
- A field without a default has to be given. There are no fields with accidental contents.
- There is no inheritance. A struct has other structs as fields, and shares behavior through [interfaces](#13-interfaces).
- The fields are in memory in the order in which they are written, as in C. The IDE shows the size, and how many bytes are unused. Larger fields first usually wastes the least.

## 10. Enums

An enum is one of a few values:

```crucio
enum Direction
{
    North,
    East,
    South,
    West,

    Direction turnRight(*self)
    {
        return switch (*self)
        {
            .North => .East,
            .East => .South,
            .South => .West,
            .West => .North,
        };
    }
}

void main()
{
    Direction start = .North;       // The type is known, so '.North' is enough.
    val next = start.turnRight();
    console.printLine("{next}, {next == .East}");
}
```

```text
East, true
```

A value can also carry data, and each has its own kind:

```crucio
enum Event
{
    KeyPressed(char8 key),
    MouseMoved(int32 x, int32 y),
    Closed,
}

void handle(Event event)
{
    switch (event)
    {
        .KeyPressed(key) => console.printLine("Key {key}"),
        .MouseMoved(x, _) => console.printLine("Mouse at {x}"),
        .Closed => console.printLine("Goodbye"),
    }
}

void main()
{
    handle(.KeyPressed('q'));
    handle(.MouseMoved(10, 20));
    handle(.Closed);
}
```

```text
Key q
Mouse at 10
Goodbye
```

The data can only be reached through a `switch`, so it is impossible to read the position of the mouse from a key.

For files and hardware, an enum without data can fix its numbers and its size:

```crucio
enum Permission : uint8
{
    Read = 4,
    Write = 2,
    Execute = 1,
}

void main()
{
    val both = cast<uint8>(Permission.Read) | cast<uint8>(Permission.Write);
    console.printLine("{both} {cast<Permission>(2)} {sizeOf<Permission>()}");
}
```

```text
6 Write 1
```

## 11. Errors

A function that can fail has a `!` in its result. In front of it stands an enum with everything that can go wrong:

```crucio
enum AgeError
{
    Empty,
    NotANumber,
    TooOld(int32 age),
}

AgeError!int32 readAge(string text)
{
    if (text.length == 0)
    {
        fail .Empty;
    }
    val age = texts.readInteger<int32>(text) catch (_) fail .NotANumber;
    if (age > 150)
    {
        fail .TooOld(age);
    }
    return age;
}

void main()
{
    for (text in ["42", "", "abc", "999"])
    {
        val age = readAge(text) catch (problem)
        {
            switch (problem)
            {
                .Empty => console.printLine("Nothing was typed"),
                .NotANumber => console.printLine("'{text}' is not a number"),
                .TooOld(years) => console.printLine("{years} years is too much"),
            }
            continue;
        };
        console.printLine("Age {age}");
    }
}
```

```text
Age 42
Nothing was typed
'abc' is not a number
999 years is too much
```

There are three things to do with an error:

| Written | Meaning |
| --- | --- |
| `try f()` | Hand it on: this function ends with the same error |
| `f() catch (e) value` | Use another value, or leave with `return`, `continue` or `fail` |
| `_ = f();` | Ignore it, visibly |

Doing nothing is not possible, because the compiler finds a forgotten error.

A plain `!` lets the compiler collect the errors itself. That is the usual choice inside of a program:

```crucio
enum NetworkError { NoConnection }
enum FormatError { WrongVersion }

NetworkError!string download() { return "version 1"; }

FormatError!int32 readVersion(string text)
{
    if (text != "version 2")
    {
        fail .WrongVersion;
    }
    return 2;
}

!int32 update()                         // Both kinds of errors.
{
    val text = try download();
    return try readVersion(text);
}

void main()
{
    val version = update() catch (problem) switch (problem)
    {
        .NoConnection => 0,
        .WrongVersion => 1,
    };
    console.printLine("{version}");
}
```

```text
1
```

`main` can be `!void`. When it ends with an error, the program prints its name and has the exit code 1.

Errors are plain results. There are no exceptions, so what a call can do is visible where it stands. A *trap*, such as an index outside of an array, is something else: it is a mistake in the program, and ends it.

## 12. Cleaning up

`defer` runs something when the block ends, whichever way that happens. So the end stands next to the beginning:

```crucio
void main()
{
    console.printLine("Open");
    defer console.printLine("Close");
    for (i in 0..2)
    {
        defer console.printLine("End of round {i}");
        console.printLine("Round {i}");
    }
}
```

```text
Open
Round 0
End of round 0
Round 1
End of round 1
Close
```

Several of them run in reverse. `errdefer` runs only if the function ends with an error, which is useful when it builds something that the caller gets if all went well.

### Resources

Memory, files and connections have to be given back exactly once. A `resource struct` lets the compiler check that:

```crucio
resource struct Ticket
{
    int32 number;

    Self take(int32 number)
    {
        console.printLine("Take {number}");
        return Self { number = number };
    }

    void giveBack(self)
    {
        console.printLine("Give back {self.number}");
    }
}

void main()
{
    val first = Ticket.take(1);
    defer first.giveBack();

    val second = Ticket.take(2);
    second.giveBack();
}
```

```text
Take 1
Take 2
Give back 2
Give back 1
```

Every way through a function has to use a resource up once: with a method that takes `self`, by returning it, or by giving it to someone else. Forgetting it is an error, and so is using it afterwards:

```crucio-error
resource struct Ticket
{
    int32 number;
    void giveBack(self) { console.printLine("{self.number}"); }
}

void main()
{
    val ticket = Ticket { number = 1 };
    if (ticket.number > 5)
    {
        ticket.giveBack();
    }
}
```

```text
sample.cru:9:9: error: 'ticket' is a resource and is not used up on every path
  9 |     val ticket = Ticket { number = 1 };
    |         ^^^^^^
    = help: release it, for example with 'defer', or pass it on
```

A resource is moved and never copied. After `val b = a;` only `b` exists. A struct that holds a resource is one itself, and releases it in its own method.

To take a resource out of a field, put another one in its place:

```crucio
resource struct Editor
{
    texts.TextBuilder content;

    void clear(*var self)
    {
        replaceValue(&var self.content, texts.TextBuilder.create()).release();
    }

    void release(self)
    {
        self.content.release();
    }
}

test "a cleared editor"
{
    var editor = Editor { content = texts.TextBuilder.create() };
    defer editor.release();
    editor.content.append("Hello");
    editor.clear();
    expect(editor.content.text() == "");
}
```

## 13. Interfaces

An interface lists functions. A type that names it after a colon has to have all of them. They count as public, even without `pub`:

```crucio
interface Animal
{
    string name(*self);
    string sound(*self);
}

struct Dog : Animal
{
    string name(*self) { return "Dog"; }
    string sound(*self) { return "Woof"; }
}

struct Cat : Animal
{
    int32 lives = 9;
    string name(*self) { return "Cat"; }
    string sound(*self) { return if (self.lives > 0) "Meow" else "…"; }
}

void listen(*Animal animal)
{
    console.printLine("{animal.name()} says {animal.sound()}");
}

void main()
{
    val dog = Dog {};
    val cat = Cat {};
    listen(&dog);
    listen(&cat);

    []*Animal all = [&dog, &cat];
    console.printLine("{all.length} animals");
}
```

```text
Dog says Woof
Cat says Meow
2 animals
```

A pointer such as `*Animal` accepts every type with that interface, and finds the right function while the program runs. If that has to be faster, use an interface in [generic code](#14-generic-code), where the compiler decides.

Interfaces that need no import make your types fit into the language:

| Declare | Then |
| --- | --- |
| `Formattable` | values can stand in a text |
| `Ordered` | values can be sorted and compared with `isLessThan` |
| `Iterable<Item>` | `for` can go over them |

```crucio
struct Fraction : Ordered, Formattable
{
    int32 top;
    int32 bottom;

    bool isLessThan(*self, *Self other)
    {
        return self.top * other.bottom < other.top * self.bottom;
    }

    void format(*self, *var TextWriter writer, FormatOptions options)
    {
        Format text = "{self.top}/{self.bottom}";
        text.writeTo(writer);
    }
}

struct Countdown : Iterable<int32>
{
    int32 current;

    ?int32 next(*var self)
    {
        if (self.current == 0)
        {
            return null;
        }
        self.current -= 1;
        return self.current + 1;
    }
}

void main()
{
    var fractions = [Fraction { top = 2, bottom = 3 }, Fraction { top = 1, bottom = 2 }];
    collections.sortItems(&var fractions[..]);
    console.printLine("{fractions[0]} {fractions[1]}");
    for (number in Countdown { current = 3 })
    {
        console.print("{number} ");
    }
    console.printLine("");
}
```

```text
1/2 2/3
3 2 1 
```

## 14. Generic code

A type in angle brackets stands for any type that is filled in later:

```crucio
struct Pair<A : Copyable, B : Copyable>
{
    A first;
    B second;

    Pair<B, A> swapped(*self)
    {
        return Pair<B, A> { first = self.second, second = self.first };
    }
}

T largestOf<T : Ordered>([]T items, T otherwise)
{
    var largest = otherwise;
    for (*item in items)
    {
        if (largest.isLessThan(item))
        {
            largest = *item;
        }
    }
    return largest;
}

void main()
{
    val pair = Pair<string, int32> { first = "Ada", second = 36 };
    console.printLine("{pair.swapped().first} {pair.swapped().second}");
    console.printLine("{largestOf([3, 9, 4], 0)} {largestOf([2.5, 1.5], 0.0)}");
}
```

```text
36 Ada
9 2.5
```

- A type parameter can also be filled in with a resource, which cannot be copied. `Copyable` says that this code needs copies.
- `T : Ordered` says what the code needs. It can use only that, so an error shows up where the function is written, and not deep inside of it when someone calls it with a wrong type. Several are joined with `+`, as in `T : Ordered + Formattable`.
- The compiler finds the types from the arguments. Where it cannot, write them: `texts.readInteger<int64>("5")`.
- Each use gets machine code of its own, as fast as if it were written by hand.

A value can be a parameter as well:

```crucio
struct RingBuffer<T : Copyable, usize size>
{
    [size]T items;
    usize written = 0;

    void add(*var self, T item)
    {
        self.items[self.written % size] = item;
        self.written += 1;
    }
}

void main()
{
    var last = RingBuffer<int32, 3> { items = [0; 3] };
    for (i in 1..=5)
    {
        last.add(i);
    }
    console.printLine("{last.items[0]} {last.items[1]} {last.items[2]}");
}
```

```text
4 5 3
```

For calculations with any type of number, use `Number`, `Integer` or `Real`:

```crucio
T averageOf<T : Real>([]T items)
{
    var T total = 0;
    for (item in items)
    {
        total += item;
    }
    return total / cast<T>(items.length);
}

void main()
{
    console.printLine("{averageOf([1.0, 2.0, 4.5])}");
}
```

```text
2.5
```

## 15. Functions as values

A function can be stored and passed on. Its type is written like its declaration, without the names:

```crucio
int32 twice(int32 number) { return number * 2; }

void main()
{
    int32(int32) change = twice;
    console.printLine("{change(21)}");
}
```

```text
42
```

An *inline function* is written where it is needed. It can use the variables around it, and never allocates:

```crucio
void main()
{
    var people = [["Ada", "London"], ["Linus", "Helsinki"], ["Grace", "New York"]];
    collections.sortItemsBy(&var people[..], bool(*[2]string a, *[2]string b)
    {
        return texts.comesBefore((*a)[1], (*b)[1]);
    });
    for (person in people)
    {
        console.printLine("{person[0]} from {person[1]}");
    }
}
```

```text
Linus from Helsinki
Ada from London
Grace from New York
```

A function that takes such a function and calls it should have a `capturing` parameter, so that it accepts those that use variables around them:

```crucio
usize countWhere<T>([]T items, capturing bool(*T) isWanted)
{
    var usize count = 0;
    for (*item in items)
    {
        count += if (isWanted(item)) 1 else 0;
    }
    return count;
}

void main()
{
    val limit = 10;
    val numbers = [4, 11, 25, 8];
    console.printLine("{countWhere(numbers[..], bool(*int32 number) { return *number > limit; })}");
}
```

```text
2
```

A capturing function sees the variables themselves and not copies, so it cannot leave the function that they belong to. One that uses nothing around it is an ordinary value, and can be kept anywhere and be given to C.

## 16. Lists, maps and sets

`std.collections` has the containers that most programs need. All of them own memory, so all of them need a `release`:

```crucio
void main()
{
    var tasks = collections.List<string>.create();
    defer tasks.release();
    tasks.append("write");
    tasks.append("test");
    tasks.insertAt(0, "plan");
    val last = tasks.removeLast() ?? "nothing";
    console.printLine("{tasks.count()} left, and {last} is done");

    var ages = collections.Map<string, int32>.create();
    defer ages.release();
    ages.set("Ada", 36);
    ages.set("Grace", 85);
    *ages.getOrAdd("Ada", 0) += 1;
    val age = ages.get("Ada");
    if (age != null)
    {
        console.printLine("Ada is {age}");
    }
    for (i, name in ages.keys())
    {
        console.printLine("{name}: {ages.values()[i]}");
    }

    var seen = collections.Set<int32>.create();
    defer seen.release();
    for (number in [3, 1, 3])
    {
        if (!seen.add(number))
        {
            console.printLine("{number} is there twice");
        }
    }
}
```

```text
2 left, and test is done
Ada is 37
Ada: 37
Grace: 85
3 is there twice
```

- `items()` gives the contents of a list as a slice, so everything that works with slices works with lists. `mutableItems()` gives one that can write.
- A map keeps the order in which its keys were added.
- When a container grows, its contents may move. Do not keep a pointer or slice into it while you add something.
- Sorting and searching are functions for slices: `sortItems`, `sortItemsBy`, `reverseItems`, `positionOfItem` and `positionInSortedItems`.

If the values are resources, `releaseEach` gives each of them back first:

```crucio
void main()
{
    var lines = collections.List<texts.TextBuilder>.create();
    defer lines.releaseEach(void(texts.TextBuilder line) { line.release(); });
    for (i in 1..=3)
    {
        var line = texts.TextBuilder.create();
        line.append("Line {i}");
        lines.append(line);
    }
    for (*line in lines.items())
    {
        console.printLine("{line.text()}");
    }
}
```

```text
Line 1
Line 2
Line 3
```

## 17. Memory safety

This is what happens to the classic mistakes of C:

| Mistake | In Crucio |
| --- | --- |
| Reading a variable before it has a value | Does not compile |
| Following a null pointer | Does not compile |
| A pointer to a variable that is gone | Does not compile |
| Forgetting to release something, or doing it twice | Does not compile, for resources |
| Forgetting an error or a case | Does not compile |
| An index that is outside, or a number that does not fit | Stops the program |
| Using memory after it was released, through another pointer | Debug builds find most cases |
| Two threads that change the same data | `--find-races` finds them |

### Pointers that may be kept

The compiler follows where each pointer and slice comes from. A function may use the pointers that it gets, but not store them for later, because the caller may have passed the address of a local variable:

```crucio-error
var string lastName = "";

void remember(string name)
{
    lastName = name;
}
```

```text
sample.cru:5:16: error: this may depend on what the caller passed as 'name', which may not live long enough
  5 |     lastName = name;
    |                ^^^^
    = help: the place it is stored in may live longer; '@escapes' before the parameter or the field says that it always does
```

`@escapes` is a promise in both directions. The function may keep the pointer, and the caller can only pass something that lives long enough:

```crucio
var string lastName = "";

void remember(@escapes string name)
{
    lastName = name;
}

void main()
{
    remember("Ada");        // A text in the program itself lives always.
    console.printLine("{lastName}");
}
```

```text
Ada
```

There are three places for it:

| Written before | Meaning |
| --- | --- |
| a parameter | The function keeps what it gets |
| a field | The field holds only what lives long enough |
| a function | The result does not point into the arguments |

You need it when you write containers and other types that hold pointers. Most code never mentions it.

### unsafe

A few things cannot be checked, such as arithmetic with pointers and most calls into C. They have to stand after `unsafe`, or in an `unsafe` block:

```crucio
void main()
{
    val numbers = [10, 20, 30];
    val start = numbers[..].pointer;
    val third = unsafe *offset(start, 2);
    console.printLine("{third}");
}
```

```text
30
```

`unsafe` does not turn anything off. Every other check in the block stays. It marks the places to look at first when memory is damaged, and a function that wraps such code safely needs no `unsafe` where it is called. If a function has rules that its callers must keep, declare it `unsafe` too.

## 18. Modules and projects

Each file is a module. What others may use is marked `pub`:

```crucio-fragment
// source/geometry/circle.cru
pub struct Circle
{
    pub float64 radius;

    pub float64 area(*self) { return 3.14159 * square(self.radius); }
}

float64 square(float64 number) { return number * number; }    // Only for this file.
```

```crucio-fragment
// source/main.cru
import geometry.circle;
import std.console as terminal;

void main()
{
    val one = circle.Circle { radius = 1 };
    terminal.printLine("{one.area()}");
}
```

The name of a module is its path below the folder `source`. Its last part is the name in the code, unless `as` gives another one. Names from a module always have its name in front, so you can see where they come from.

### project.cru

```crucio-fragment
Project project = Project
{
    name = "game",
    version = "1.0.0",
    outputs = [
        Output { name = "game", hasConsole = false },
        Output { name = "server", source = "source/server.cru" },
        Output { name = "engine", kind = .StaticLibrary },
    ],
    dependencies = [
        Dependency { name = "json", git = "https://example.com/json", version = "1.2.0" },
        Dependency { name = "shared", path = "../shared" },
    ],
    files = ["c/sound.c"],
    includeFolders = ["c/include"],
    libraries = if (target.operatingSystem == .Windows) ["user32"] else [],
};
```

This is Crucio code that has only values. It can look at `target`, but cannot call anything, so it is safe to open a project of somebody else.

| Field | |
| --- | --- |
| `outputs` | The programs and libraries to build. Without it, one program with the name of the project |
| `dependencies` | Other projects, from Git or from a folder. `import json.parser;` uses a module of one |
| `files` | C and C++ files, object files and libraries that become a part of the program |
| `libraries` | Libraries of the system |
| `frameworks` | Frameworks of macOS |
| `includeFolders`, `definitions` | Where C headers are, and macros for them |
| `targets` | The systems to build for, such as `x86_64-windows` |

### A library and a program side by side

`crucio create --kind static-library shapes` makes a project that builds a library. A program next to it names the folder, and can then import the library by its name:

```crucio-fragment
// app/project.cru
Project project = Project
{
    name = "app",
    dependencies = [Dependency { name = "shapes", path = "../shapes" }],
};
```

`crucio run` in the folder of the program compiles the library along with it, so there is nothing to build first. `crucio build` in the folder of the library makes a file and a C header for programs in other languages.

In the IDE, both can be open at once:

- The plus above the list of files opens another project next to the first one. "New project…" in the File menu makes one, and asks whether it is a program or a library.
- A click on a project with the right mouse button offers what can be done with it. "Use another project in it…" writes the dependency into `project.cru`.
- The button with the name of a project at the top chooses which one runs and is built. The list marks it with a small green arrow.
- Changes in the library count for the program at once, even before they are saved, and renaming something changes both.

Versions of packages are tags in their Git repository. `project.lock` remembers the exact state of each, so everybody who builds the project gets the same. Put it under version control, and leave out the folder `build`.

## 19. Tests and documentation

Tests stand next to the code that they test:

```crucio
/// How many words a text has.
///
/// ```crucio
/// expect(sample.countWords("one two") == 2);
/// ```
pub usize countWords(string text)
{
    var usize count = 0;
    for (_ in texts.splitWords(text))
    {
        count += 1;
    }
    return count;
}

test "words are counted"
{
    expect(countWords("") == 0);
    expect(countWords("  a  b ") == 2);
}
```

`crucio test` runs all of them, and `crucio test words` only those with "words" in their name. If an `expect` is false, it shows both sides of the comparison, and the test goes on. A test can use `try`, and fails when that ends it with an error. It also fails if it does not release all of its memory. Tests are not a part of the finished program.

Comments with `///` describe what follows them. They are written in Markdown, the IDE shows them, and `crucio doc` makes web pages of them. The samples in them run with the tests, so they cannot become wrong.

## 20. Files, programs, time and JSON

### Files

```crucio
!void main()
{
    try files.writeTextFile("notes.txt", "First\nSecond\n");
    defer files.deleteFile("notes.txt") catch (_) {};

    val text = try files.readTextFile("notes.txt");
    defer text.release();
    for (i, line in texts.splitLines(text.text()))
    {
        console.printLine("{i + 1}: {line}");
    }

    val missing = files.readTextFile("nothing.txt") catch (problem)
    {
        console.printLine("Cannot read it: {problem}");
        return;
    };
    missing.release();
}
```

```text
1: First
2: Second
Cannot read it: it does not exist
```

For large files, `files.openForReading` and its relatives give a `File` that is read and written in parts. `readFolder`, `createFolders`, `copyFile`, `move` and more work with whole files, and `fileNameOf`, `extensionOf` and `folderOf` with their paths. A path has `/` between its parts on every system.

### Arguments, input and other programs

```crucio
!void main()
{
    val arguments = processes.programArguments();
    defer arguments.release();
    console.printLine("{arguments.count()} arguments");

    val home = processes.environmentVariable("NO_SUCH_VARIABLE");
    if (home == null)
    {
        console.printLine("The variable is not set");
    }
    else
    {
        home.release();
    }

    while (true)
    {
        val line = console.readLine() ?? break;
        defer line.release();
        console.printLine("You typed {line.text()}");
    }
}
```

```text
0 arguments
The variable is not set
```

`processes.runProgram(["git", "status"])` starts another program and waits for it. `runProgramForOutput` also gives you what it wrote, and `startProgram` lets you talk to it while it runs.

### Time

```crucio
void main()
{
    val start = time.steadyTime();
    time.sleepFor(20 * time.millisecond);
    val passed = time.steadyTime() - start;
    console.printLine("{passed >= 20 * time.millisecond}");

    val moment = time.DateAndTime.fromTime(0);
    console.printLine("{moment}");
}
```

```text
true
1970-01-01 00:00:00
```

Times and durations are whole numbers of nanoseconds. `currentTime` is the clock on the wall, and `steadyTime` is for measuring.

### JSON

```crucio
!void main()
{
    val document = try json.readJson("""{"name": "Ada", "languages": ["English", "French"], "address": {"city": "London"}}""");
    defer document.release();
    val person = document.root();
    val name = person.member("name").text() ?? "unknown";
    val street = person.member("address").member("street").text() ?? "unknown";
    console.printLine("{name} lives in the street '{street}'");
    for (language in person.member("languages").items())
    {
        val spoken = language.text() ?? "?";
        console.printLine("- {spoken}");
    }
}
```

```text
Ada lives in the street 'unknown'
- English
- French
```

A value that is not there gives `null` at the end, however deep you ask, so one `??` is enough. `json.JsonWriter` writes JSON.

## 21. Threads

The simplest way to use all processors is to call a function for each part of the work. It returns when everything is done, so the function can use the variables around it:

```crucio
void main()
{
    var squares = [cast<uint64>(0); 1000];
    threads.runForEachIndex(squares.length, void(usize i)
    {
        squares[i] = i * i;
    });
    console.printLine("{squares[999]}");
}
```

```text
998001
```

Each call here writes to its own element. Data that several threads change needs protection. `Guarded` lets only one of them in at a time:

```crucio
void main()
{
    var total = threads.Guarded<uint64>.create(0);
    threads.runForEachIndex(100, void(usize i)
    {
        total.use(void(*var uint64 sum) { *sum += i; });
    });
    console.printLine("{total.copy()}");
    total.release();
}
```

```text
4950
```

For a single number, an atomic is faster:

```crucio
var atomics.Atomic<int32> visitors = atomics.Atomic<int32>.fromValue(0);

void main()
{
    threads.runForEachIndex(1000, void(usize _) { _ = atomics.addAtomically(&var visitors, 1); });
    console.printLine("{visitors.load()}");
}
```

```text
1000
```

`threads.startThread(data, work)` starts one thread for a longer job, and `waitForEnd` ends it. There are also `Lock` and `Signal` for everything else.

The compiler does not check that threads share data correctly. `crucio run --find-races` watches a program on Linux while it runs, and reports both places when two threads collide.

## 22. Code that runs while compiling

Most functions can also run in the compiler. The program then contains only the result:

```crucio
[256]uint8 makeTable()
{
    var result = [cast<uint8>(0); 256];
    for (i in 0..256)
    {
        var value = i;
        for (_ in 0..8)
        {
            value = if (value & 1 == 1) (value >> 1) ^ 0x8C else value >> 1;
        }
        result[i] = cast<uint8>(value);
    }
    return result;
}

[256]uint8 table = makeTable();     // Globals are always computed while compiling.

void main()
{
    val answer = comptime mathematics.integerPowerOf(3, 4);
    console.printLine("{table[1]} {answer}");
}
```

```text
94 81
```

A mistake in such code, such as an index that is outside, is an error of the compiler, with the place where it happened. The code cannot reach files or the network, except for `embed("logo.png")`, which puts the bytes of a file into the program.

`comptime if` leaves out what is not for this system or this type:

```crucio
string nameOfSystem()
{
    comptime if (target.operatingSystem == .Windows)
    {
        return "Windows";
    }
    else
    {
        return "a Unix";
    }
}

test "there is a name"
{
    expect(nameOfSystem().length > 0);
}
```

`typeInfo` describes a type. Together with `comptime for`, one function can work with the fields of every struct:

```crucio
struct Settings
{
    int32 width = 800;
    bool isLarge = false;
    string title = "Game";
}

void printFields<T>(*T value)
{
    comptime for (field in typeInfo<T>().fields)
    {
        console.printLine("{field.name} = {*field.pointerIn(value)}");
    }
}

void main()
{
    val settings = Settings {};
    printFields(&settings);
    console.printLine("{sizeOf<Settings>()} bytes");
}
```

```text
width = 800
isLarge = false
title = Game
24 bytes
```

A function that returns `Type` makes types:

```crucio
Type smallestInteger<int64 largest>()
{
    if (largest < 256) { return uint8; }
    if (largest < 65536) { return uint16; }
    return uint64;
}

type Level = comptime smallestInteger<100>();
type Score = comptime smallestInteger<50_000>();

void main()
{
    console.printLine("{typeName<Level>()} {typeName<Score>()}");
}
```

```text
uint8 uint16
```

## 23. C and C++

Crucio reads C headers directly. There is nothing to generate and nothing to declare:

```crucio
import c "stdlib.h" as stdlib;
import c "math.h" as cMath;

void main()
{
    console.printLine("{cMath.hypot(3, 4)}");
    console.printLine("{stdlib.abs(-5)} {stdlib.RAND_MAX > 1000}");
}
```

```text
5.0
5 true
```

The header brings functions, structs, enums, variables, and macros that are values, with their comments. The IDE suggests them after the dot.

- A call that takes or returns pointers is `unsafe`, because C does not say what it does with them.
- A pointer from C can be `null`, so it is a `?*T`. Check it, or use `?? return`.
- C wants texts that end with a zero. Texts that are written in the code do, so `"title".pointer` works. For others, `operatingSystem.ZeroEndedText` makes a copy.
- Fields of a C struct that you leave out are zero.

This wraps a function of C, so that the rest of the program needs no `unsafe`:

```crucio
import c "stdlib.h" as stdlib;

?int64 numberFromVariable(string name)
{
    var text = processes.environmentVariable(name) ?? return null;
    defer text.release();
    text.append("\0");
    return unsafe stdlib.strtoll(text.text().pointer, null, 10);
}

void main()
{
    val number = numberFromVariable("NO_SUCH_VARIABLE") ?? 0;
    console.printLine("{number}");
}
```

```text
0
```

### C files in the program

The compiler contains Clang, so a project can have C, C++ and Objective-C files: `files = ["c/sound.c"]`, or `crucio run sound.c main.cru` without a project. Libraries work in the same way, as `files = ["external/libSDL3.a"]` for one that becomes a part of the program, and `libraries = ["m"]` for one of the system. [Using SDL3](sdl3.md) goes through all steps with a real library.

C++ headers cannot be read yet. Give C++ code a few functions with `extern "C"`, and declare those in a C header.

### Crucio for C programs

`pub extern "C"` makes a function that C can call:

```crucio
pub extern "C" int32 addNumbers(int32 a, int32 b)
{
    return a + b;
}
```

`crucio build --kind static-library` or `--kind shared-library` builds a library and writes its C header next to it, with the comments.

## 24. Vectors

`vector<T, n>` holds several numbers that the processor calculates with at once. They are also practical for positions and colors:

```crucio
type Vec3 = vector<float32, 3>;

void main()
{
    Vec3 position = [1, 2, 3];
    Vec3 speed = [0, 0.5, 0];
    val next = position + speed * 2;
    console.printLine("{next.x} {next.y} {next.z}");
    console.printLine("{vectors.dotProduct(position, [1, 1, 1])}");

    val isLarge = vectors.areLess([2, 2, 2], position);
    console.printLine("{vectors.countTrue(isLarge)} are larger than 2");
}
```

```text
1.0 3.0 3.0
6.0
1 are larger than 2
```

All operators work on each element. `std.vectors` compares, selects, sums up, and has functions for geometry. A `vector<float32, 3>` takes 16 bytes, so do not use it to describe the layout of a file.

## 25. Memory by hand

Containers get their memory from an allocator. Usually that is the one of the system, but a program can choose. An arena releases everything at once, which is fast and simple for work with a clear end:

```crucio
void main()
{
    var arena = memory.ArenaAllocator.create();
    defer arena.release();
    var numbers = collections.List<int32>.createWithAllocator(&var arena);
    for (i in 0..1000)
    {
        numbers.append(i);
    }
    console.printLine("{numbers.count()}");
    numbers.release();
}
```

```text
1000
```

`BufferAllocator` works on an array, so a program can run without asking the system for memory at all. Your own allocator is a type with the interface `memory.Allocator`.

To write a container yourself, allocate items directly. This is `unsafe`, because the items have no value yet:

```crucio
resource struct Stack<T : Copyable>
{
    []var T items;
    usize count = 0;

    Self create(usize capacity)
    {
        return Self { items = unsafe memory.allocateItems<T>(memory.defaultAllocator(), capacity) };
    }

    void push(*var self, @escapes T item)
    {
        self.items[self.count] = item;
        self.count += 1;
    }

    ?T pop(*var self)
    {
        if (self.count == 0)
        {
            return null;
        }
        self.count -= 1;
        return self.items[self.count];
    }

    void release(self)
    {
        unsafe memory.releaseItems(memory.defaultAllocator(), self.items);
    }
}

void main()
{
    var stack = Stack<int32>.create(10);
    defer stack.release();
    stack.push(1);
    stack.push(2);
    console.printLine("{stack.pop() ?? 0} {stack.pop() ?? 0} {stack.pop() ?? 0}");
}
```

```text
2 1 0
```

In debug builds, the usual allocator stops the program when memory is released twice or written to after its end, and lists what was never released.

## 26. Building and shipping

### Modes

| Mode | Fast code | Checks | Use it |
| --- | --- | --- | --- |
| `debug` | No | Yes, also for memory | While you write the program. It builds fastest |
| `release-safe` | Yes | Yes | For almost everything that you give to others |
| `release-fast` | Yes | No | When measuring shows that the checks cost too much |

`crucio build --mode release-safe` chooses one. In `release-fast`, what would have been a trap is undefined behavior as in C, so test in another mode first.

### Other systems

Every compiler builds for every system, without installing anything:

```
crucio build --mode release-safe --target x86_64-windows
crucio build --mode release-safe --target aarch64-linux
```

The processors are `x86_64` and `aarch64`, and the systems `linux`, `windows`, `macos` and `android`. A program for Linux contains its C library, so one file runs on every distribution. For Android it becomes a library that an app loads. C libraries that you use must exist for the target too.

### Libraries

`--kind` makes a `static-library`, a `shared-library` or an `object` in place of a program. In a project, that is the `kind` of an output.

### The debugger

A debugger stops a program where you want, and shows what is in it. In the IDE:

![A program that has stopped in the IDE, with its variables below](images/debugger.png)

1. Click next to a line number. The red dot is a *breakpoint*: the program stops before it runs this line.
2. Press **Debug**. The IDE builds the program in debug mode and starts it.
3. When it stops, the page **Debugger** shows all variables and how the program got there. Rest the mouse on a name in the code to see its value.
4. The buttons at the top go on: to the next breakpoint, to the next line, into the function that the line calls, or out of this one.

There is more in the same places:

- A click with the right mouse button next to a line number gives a breakpoint a condition, such as `count > 10`, or lets it print a message instead of stopping.
- The pen next to a variable gives it another value.
- Below the variables, you can type an expression to watch. It can use fields, elements, `count()` of a list and all operators, but not your own functions.
- When a check fails or the program crashes, it stops there first, so that you can see why.
- **Pause** stops a program that does not come to an end. It stops at the next line that it runs, so not while it waits for input.

Steps go through your own code. The standard library and C run as a whole.

Other editors can do the same with `crucio debug-adapter`, which speaks the Debug Adapter Protocol. Debug builds can also be opened in GDB, LLDB and Visual Studio, which show variables with their Crucio types and know C as well. `--debug-info` adds the same to the release modes.

## 27. Close to the hardware

Volatile access happens exactly as it is written, which registers of devices need. Inline assembly reads and writes variables by name:

```crucio-fragment
unsafe volatileWrite(statusRegister, 0x01);

uint64 readCycles()
{
    var uint32 low = 0;
    var uint32 high = 0;
    unsafe asm("rdtsc")
    {
        out("eax") low,
        out("edx") high,
    };
    return cast<uint64>(high) << 32 | low;
}
```

The targets `x86_64-none` and `aarch64-none` are for kernels and firmware. There, a program brings its own start and says what a failed check does. See [Without an operating system](reference.md#183-without-an-operating-system) in the reference.

## 28. Style

`crucio format` takes care of spaces, braces and empty lines, and the IDE does the same with *Clean up style*. The rest is up to you:

- Types and the values of enums are in `PascalCase`. Functions, variables, fields and parameters are in `camelCase`. The compiler warns about others.
- Prefer whole words: `removeLast`, not `rmLst`. A long name is read more often than it is typed.
- A `bool` reads like a statement: `isOpen`, `hasName`, `wasFound`.
- Use `val` until something has to change.
- Put `defer` directly after what it cleans up.
- Return errors for what can happen, such as a missing file, and let a trap stop what must not happen.

## 29. Coming from C and C++

| C or C++ | Crucio |
| --- | --- |
| `int x = 5;` | `var int32 x = 5;` or `var x = 5;` |
| `const int x = 5;`, `auto` | `val x = 5;` |
| `const T*`, `T*` | `*T`, `*var T` |
| `T*` that may be null | `?*var T` |
| `T* p, size_t n`, `std::span<T>` | `[]var T` |
| `std::string_view`, `std::string` | `string`, `texts.TextBuilder` |
| `std::vector`, `std::unordered_map` | `collections.List`, `collections.Map` |
| `std::optional<T>` | `?T` |
| `std::variant`, tagged union | `enum` with data |
| `std::expected<T, E>`, exceptions | `E!T`, with `try`, `catch` and `fail` |
| Destructor, RAII | `resource struct` and `defer` |
| `p->x` | `p.x` |
| `a ? b : c` | `if (a) b else c` |
| `(int)x`, `static_cast` | `cast<int32>(x)`, or `truncate` |
| `reinterpret_cast` | `unsafe bitCast<T>(x)` |
| `i++` | `i += 1` |
| `for (int i = 0; i < n; ++i)` | `for (i in 0..n)` |
| `case 1: case 2: … break;` | `1, 2 => …,` |
| Lambda `[&](int x) { … }` | `void(int32 x) { … }` |
| Template with concepts | `T name<T : Interface>(…)` |
| `constexpr`, `consteval` | `comptime` |
| `virtual`, abstract class | `interface`, used through a pointer |
| `#include "x.h"` | `import c "x.h" as x;`, or a Crucio module |
| `#ifdef _WIN32` | `comptime if (target.operatingSystem == .Windows)` |
| `static` function in a file | Everything without `pub` |
| `printf("%d", x)` | `console.printLine("{x}");` |
| `assert` in a test | `expect` in a `test` |
| CMake, make | `project.cru` |
