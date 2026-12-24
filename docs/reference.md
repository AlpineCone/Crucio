# Crucio language reference

This document describes the language and its standard library exactly, for looking things up. To learn Crucio, start with the [guide](guide.md).

[grammar.lark](grammar.lark) is the formal grammar. It decides what parses, and this document decides what a program that parses means. `check-grammar` in `tools` checks that every sample here parses in exactly one way. What the compiler cannot do yet is listed in the [README](../README.md#known-gaps).

Three words have a fixed meaning in this document:

- **Error**: the compiler rejects the program.
- **Trap**: the program stops with a message and a source location. Traps exist in `debug` and `release-safe`. In `release-fast` the same mistake is undefined behavior.
- **Unsafe**: allowed only inside `unsafe`.

## Contents

1. [Source files](#1-source-files): [Keywords](#keywords), [Literals](#literals)
2. [Types](#2-types): [Built-in types](#21-built-in-types), [Compound types](#22-compound-types), [Vectors](#23-vectors), [Conversions](#24-conversions)
3. [Variables](#3-variables)
4. [Expressions](#4-expressions): [Operators](#41-operators), [Arithmetic](#42-arithmetic), [Equality](#43-equality), [Arrays, slices and pointers](#44-arrays-slices-and-pointers), [Null](#45-null), [Conditional values](#46-conditional-values)
5. [Statements](#5-statements): [switch](#51-switch)
6. [Functions](#6-functions): [Inline functions](#61-inline-functions)
7. [Types you define](#7-types-you-define): [Structs](#71-structs), [Enums](#72-enums), [Unions](#73-unions), [Interfaces](#74-interfaces), [Aliases](#75-aliases)
8. [Errors and cleanup](#8-errors-and-cleanup): [Errors](#81-errors), [defer and errdefer](#82-defer-and-errdefer), [Resources](#83-resources)
9. [Memory safety](#9-memory-safety): [What is guaranteed](#91-what-is-guaranteed), [Scoped pointers](#92-scoped-pointers), [unsafe](#93-unsafe), [Build modes](#94-build-modes)
10. [Generics](#10-generics)
11. [Compile time](#11-compile-time)
12. [Text and the standard library](#12-text-and-the-standard-library): [Text formatting](#text-formatting), [Modules for text](#modules-for-text), [Files and folders](#files-and-folders), [Time](#time), [Programs](#programs), [JSON](#json), [Mathematics](#mathematics), [Lists, maps and sets](#lists-maps-and-sets), [Vectors in the library](#vectors-in-the-library), [Memory](#memory)
13. [Modules](#13-modules)
14. [C and C++](#14-c-and-c)
15. [Threads](#15-threads)
16. [Tests](#16-tests)
17. [Programs and projects](#17-programs-and-projects): [What a build produces](#171-what-a-build-produces), [Cross-compiling](#172-cross-compiling), [Packages](#173-packages), [Debug information](#174-debug-information), [Documentation](#175-documentation), [Formatting](#176-formatting), [Editors](#177-editors), [Finding data races](#178-finding-data-races)
18. [Hardware access](#18-hardware-access): [Volatile access](#181-volatile-access), [Inline assembly](#182-inline-assembly), [Without an operating system](#183-without-an-operating-system)
19. [Attributes](#19-attributes)

## 1. Source files

- Files are UTF-8 and end in `.cru`. One file is one module.
- Comments are `// line` and `/* block */`. Block comments do not nest. `///` before a declaration documents it.
- Names use letters, digits and `_`, and do not start with a digit. `_` alone discards a value.
- White space has no meaning except to separate tokens and to tell `@align(16)` from `@escapes (T)`.

Style is fixed: PascalCase for types and enum values, camelCase for functions, parameters, locals and fields. A name that breaks the style is a warning, unless it is one of C, in `extern "C"`. The standard library puts every opening brace of a block on its own line, and prefers long names that explain themselves.

### Keywords

`as` `asm` `break` `capturing` `catch` `comptime` `continue` `defer` `else` `enum` `errdefer` `extern` `fail` `false` `for` `if` `import` `in` `interface` `null` `pub` `resource` `return` `self` `struct` `switch` `test` `true` `try` `type` `union` `unsafe` `val` `var` `while`

After a dot, and as a field name in a struct literal, a keyword is an ordinary name. C libraries have fields such as `event.type`.

The names of the built-in types, and `Self` inside a type, cannot be redefined.

### Literals

| Kind | Examples | Type |
| --- | --- | --- |
| Integer | `42`, `1_000_000`, `0xFF`, `0b1010`, `0o755` | Taken from context, else `int32`, else `int64` if too large |
| Float | `1.5`, `2.0e-3` | Taken from context, else `float64` |
| Character | `'a'`, `'\n'`, `'\u{1F600}'` | Taken from context, else `char8` for ASCII and `char32` otherwise |
| String | `"text\n"` | `string` |
| Raw string | `"""no \escapes"""` | `string` |

A literal that does not fit its type is an error. A leading zero is an error, so `012` is never octal. The bytes of a string literal are followed by a zero byte that is not counted in its length, so a literal can be passed to C as `*char8`.

## 2. Types

### 2.1 Built-in types

| Types | Notes |
| --- | --- |
| `int8` `int16` `int32` `int64` `int128` | Signed, two's complement |
| `uint8` `uint16` `uint32` `uint64` `uint128` | Unsigned |
| `isize` `usize` | Signed and unsigned, as wide as a pointer |
| `float16` `float32` `float64` `float128` | IEEE 754 |
| `char8` `char16` `char32` | Text units. `char8` and `char16` hold any unit; `char32` holds one Unicode code point |
| `bool` | `true` or `false`. No other type converts to it |
| `void` | No value |
| `never` | The type of code that does not finish |
| `string` | Alias of `[]char8` |
| `vector<T, n>` | `n` numbers or bools that are computed with all at once, see [Vectors](#23-vectors) |

Lengths, sizes and positions are `usize`, and the distance between two pointers is `isize`. Both are types of their own, not aliases of `uint64` and `int64`. The first version targets 64-bit systems only.

### 2.2 Compound types

Types are read from left to right.

| Written | Meaning |
| --- | --- |
| `*T` | Pointer to one `T`; cannot write through it |
| `*var T` | Pointer to one `T`; can write through it |
| `[]T`, `[]var T` | Slice: a pointer and a `usize` length |
| `[n]T` | Array of `n` values, copied as a whole. `n` is known at compile time |
| `?T` | A `T` or `null` |
| `!T` | A `T` or an error; the compiler works out which errors |
| `E!T` | A `T` or an error of enum `E` |
| `R(A, B)` | Function that takes `A` and `B` and returns `R` |
| `*void`, `*var void` | Untyped pointer, for C |

A function type is a declaration with its names removed. `*Node(int32)` therefore returns a `*Node`. An optional function needs parentheses:

```crucio-statements
?(void(int32)) onResize = null;
```

`capturing` in front of a function type allows functions that use variables around them, see 6.1: `capturing bool(*Person)`. Where a prefix stands before it, it needs parentheses too.

`?*T` and an optional function have the size of a plain pointer. Pointers and slices are never null.

`*T` promises only that you cannot write through it. Somebody else may hold a `*var T` to the same value.

### 2.3 Vectors

```crucio-statements
vector<float32, 3> position = [1, 2, 3];
var speed = position * 2;
speed.x += position.y;
val isSame = speed == position;
```

- A vector has 1 to 256 elements, which are numbers or bools. Array literals make one where the type is known.
- The arithmetic, bit and shift operators work on each element. In debug and safe builds they trap if one element does not fit. A single number on one side goes with every element. The two vectors must have the same type otherwise.
- `==` and `!=` compare all elements and give one `bool`, as for arrays. `std.vectors` compares each of them, and has sums, products, choosing between elements, and geometry.
- Elements are used like those of an array: `v[i]`, `v.length`, `v[..]`, and `for (x in v)`. The first four are also called `x`, `y`, `z` and `w`.
- `cast` turns an array into a vector with the same elements and back, and changes the type of every element: `cast<vector<int32, 4>>(v)`.
- The size is the next power of two, and so is the alignment. A `vector<float32, 3>` therefore takes 16 bytes. Each bool takes a byte.

### 2.4 Conversions

These happen without being written:

- A function to a capturing one with the same parameters and result
- An integer to a wider integer that holds every value of the first, such as `uint8` to `int16`. The same rule applies between floats.
- `uint8`, `uint16` and `uint32` to `usize`, and `usize` to `uint64` or `uint128`. `int8`, `int16`, `int32`, `uint8` and `uint16` to `isize`, and `isize` to `int64` or `int128`. These hold on 32-bit and 64-bit systems alike, so `uint64` to `usize` needs a `cast`.
- `*var T` to `*T`, and `[]var T` to `[]T`.
- `*T` to `*void`, and `*var T` to `*var void`. The way back is a `bitCast`.
- Both of these also behind a `?`, such as `?*var T` to `?*T`.
- `T` to `?T`, `!T` or `E!T`, and `null` to `?T`.
- `never` to any type.
- `*T` to `*I` when `T` declares interface `I`, and the same for `*var`.

Everything else is written:

| Function | Effect |
| --- | --- |
| `cast<T>(x)` | Converts numbers, characters, and enums to or from integers. Traps if the value does not fit. A float becomes an integer by dropping its fraction, and a shorter float by rounding to the nearest value |
| `truncate<T>(x)` | Keeps the low bits of an integer |
| `bitCast<T>(x)` | Reads the bytes as another type of the same size, which can be any that is not a resource. Unsafe |

## 3. Variables

```crucio-statements
int32 count = 5;
var int32 total = 0;
val ratio = 0.5;
var index = 0;
```

- A variable is immutable unless it is declared with `var`. Immutability covers the whole value: fields and array elements of an immutable variable cannot change either.
- `val` and `var` without a type take the type of the value.
- Every variable has an initial value. Each statement declares one variable.
- Declaring a name that is already visible in the function is an error. A local may not hide a global of the same module either.
- `unsafe uninitialized<T>()` gives memory without a value, for large buffers.

Globals follow the same rules, and their values are computed at compile time. There is no start-up code and no order problem. `@threadLocal` gives each thread its own copy.

```crucio
pub uint32 maxUsers = 1000;
var uint64 nextId = 1;
@threadLocal var int32 lastError = 0;
```

## 4. Expressions

### 4.1 Operators

From tightest to loosest:

| Level | Operators |
| --- | --- |
| 1 | `x.y` `f(x)` `a[i]` `a[i..j]` |
| 2 | `-x` `!x` `~x` `*p` `&x` `&var x` `try x` `comptime x` `unsafe x` |
| 3 | `*` `/` `%` `*%` |
| 4 | `+` `-` `+%` `-%` |
| 5 | `<<` `>>` |
| 6 | `&` |
| 7 | `^` |
| 8 | <code>&#124;</code> |
| 9 | `==` `!=` `<` `<=` `>` `>=` |
| 10 | `&&` |
| 11 | <code>&#124;&#124;</code> |
| 12 | `??` |
| 13 | `catch`, `if else` |

- Bit operators bind tighter than comparisons, unlike in C, so `flags & mask == 0` means `(flags & mask) == 0`.
- Comparisons do not chain: `a < b < c` is an error.
- Assignment is a statement and not an expression. The forms are `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`, `+%=`, `-%=` and `*%=`. There is no `++`.
- Operands, arguments and field values are evaluated from left to right.
- `&&`, `||` and `??` evaluate the right side only when it is needed.

### 4.2 Arithmetic

- Both sides must have the same type after the implicit conversions of 2.4. Mixing signed and unsigned values of the same width is an error.
- `+`, `-`, `*`, unary `-` and `/` trap when the result does not fit. `/` and `%` trap when dividing by zero.
- `+%`, `-%` and `*%` wrap around in every build mode.
- Integer division rounds toward zero, and `%` has the sign of the left side.
- A shift by the width of the type or more traps. `>>` keeps the sign of a signed value.
- Float arithmetic follows IEEE 754 and does not trap.

### 4.3 Equality

`==` and `!=` work on all types except functions, unions and types that contain them. Structs, arrays and enums compare part by part. Slices compare their lengths and contents, so `name == "Ada"` works. Pointers compare addresses.

### 4.4 Arrays, slices and pointers

```crucio-statements
[4]int32 primes = [2, 3, 5, 7];
var [256]uint8 buffer = [0; 256];
val middle = primes[1..3];
val rest = primes[1..];
[]var uint8 writable = &var buffer[..];
writable[0] = 1;
*var uint8 first = &var buffer[0];
*first = 2;
```

- `a[i..j]` includes `i` and excludes `j`. Either end may be left out.
- A list such as `[1, 2, 3]` can stand where a read-only slice is wanted. If its values are known at compile time it is a part of the program, and otherwise it lives until the end of the block around the statement. `[]` is an empty slice.
- An index may be any integer type. A negative one counts as outside the array.
- An index or range outside the array traps, or is an error when the compiler can see it.
- `a[i..j]` is read-only. `&var a[i..j]` is writable and needs a mutable `a`.
- `x.y` works on a struct and on a pointer to one.
- Arrays and slices have a `.length`. A slice also has a `.pointer` to its first element, for C.
- Pointer arithmetic is unsafe. It uses `offset(p, n)`, and `sliceFrom(p, n)` builds a slice from a pointer.

### 4.5 Null

```crucio-statements
val node = findNode(key);
if (node != null)
{
    use(node);
}
val size = config.size ?? 64;
val user = currentUser() ?? return;
```

After a check against `null`, an immutable local has its non-null type. This works through `&&`, `||`, `!`, and an early exit such as `if (node == null) { return; }`. It does not apply to `var` variables or fields, because they could change after the check. Copy them to a `val` first.

The right side of `??` may be a value, `return`, `break`, `continue` or `fail`.

### 4.6 Conditional values

```crucio-statements
val larger = if (a > b) a else b;
```

There is no `? :` operator.

## 5. Statements

Bodies always have braces, except after `else if`. An expression alone is not a statement, only a call is. A call whose result is not `void` or `never` must be used, or discarded with `_ = f();`.

```crucio-statements
for (item in items) { process(item); }
for (i in 0..10) { console.printLine("{i}"); }
for (letter in 'a'..='z') { console.printLine("{letter}"); }
for (i, item in items) { console.printLine("{i}: {item}"); }
for (*var item in &var items) { item.reset(); }

rows: for (row in grid)
{
    for (cell in row)
    {
        if (cell == 0) { continue rows; }
    }
}

while (queue.length() > 0) { step(); }
```

- `0..10` stops at 9, and `0..=10` includes 10.
- `for (i, item in items)` also gives the index, as a `usize`.
- `for` works on ranges, arrays, slices and iterators. An iterator declares `Iterable<Item>` and has `?Item next(*var self)`, which gives `null` at the end. The loop uses a copy of it, or the original after `for (item in &var iterator)`.
- `break` and `continue` may name a labeled loop.

### 5.1 switch

```crucio-statements
val price = switch (seat)
{
    .Standard => 10,
    .Premium, .Box => 25,
    .Custom(amount) => amount,
};

switch (code)
{
    0 => console.printLine("ok"),
    1..=9 =>
    {
        log(code);
        retry();
    }
    else => return,
}
```

- Every possible value must be covered, or there must be an `else`. A case that can never match is an error.
- It works on enums, integers, characters, `bool` and strings.
- Cases do not fall through.
- `.Custom` without parentheses matches whatever the data is, and `_` skips one part of it. A case that names data is the only one of its arm.
- An arm is an expression followed by `,`, or a block. When the `switch` gives a value, a block arm must not reach its end.
- `.Custom(*x)` and `.Custom(*var x)` give a pointer to the data instead of a copy. Assigning to the switched variable inside that arm is an error.

## 6. Functions

```crucio
int32 add(int32 a, int32 b)
{
    return a + b;
}

void greet(string name, string greeting = "Hello")
{
    console.printLine("{greeting}, {name}");
}

never crash(string message)
{
    console.printErrorLine("{message}");
    processes.exitProgram(1);
}
```

- Functions may be used before they are declared.
- Parameters are immutable, and each call gets its own copy. The compiler skips the copy only where it can prove that nobody could tell, because a hidden reference would let a `*var` elsewhere change a parameter during the call.
- Parameters with a default value come last.
- Two functions in one scope cannot have the same name. There is no overloading.
- A function that returns a value must not reach its end.
- **A `never` function is an error if any path returns or reaches the end.** Code after a call to one is an error, because it cannot run.
- Functions cannot be declared inside functions. Use an inline function.

### 6.1 Inline functions

```crucio-statements
val limit = 30;
val found = people.find(bool(*Person person) { return person.age > limit; });
```

An inline function is a declaration without a name. It never allocates.

- One that uses nothing around it is an ordinary function value, and its type is an ordinary function type such as `bool(*Person)`.
- It may use immutable and mutable locals around it, and `self`. Those are captured by reference: it sees later changes, and its own changes are seen outside. Its type is then a capturing one, `capturing bool(*Person)`.
- A capturing function follows the rules for scoped pointers in 9.2, so it cannot outlive what it uses. C cannot take one.
- A resource around it can be used, but not used up, because the function may run more than once.
- What an inline function is given may be gone after the call, so it cannot keep that in a variable around it.

A parameter of a capturing type takes both kinds, so most functions that call what they are given should have one:

```crucio
usize count<T>([]T items, capturing bool(*T) isWanted)
{
    var usize total = 0;
    for (*item in items)
    {
        if (isWanted(item)) { total += 1; }
    }
    return total;
}
```

A capturing function is as large as two pointers, one to the code and one to what it uses. An ordinary one is a single pointer, as in C.

## 7. Types you define

### 7.1 Structs

```crucio
pub struct Point
{
    pub float32 x;
    pub float32 y = 0;

    pub float32 length(*self)
    {
        return math.sqrt(self.x * self.x + self.y * self.y);
    }

    pub void scale(*var self, float32 factor)
    {
        self.x *= factor;
        self.y *= factor;
    }

    pub Point zero()
    {
        return Point { x = 0 };
    }
}
```

- A literal names its fields. A field may be left out only if it has a default.
- Fields are laid out in order, as in C. `@packed` removes the space between them, and `@align(16)` raises the alignment, to at most 4096. No pointer can lead to a field of a packed struct that is not aligned, so copy such a field into a variable first.
- A method takes `*self` to read, `*var self` to change, and `self` to take the value. `p.scale(2)` passes the address of `p`, and it is an error if `p` is immutable.
- A function without `self` is called on the type: `Point.zero()`.
- `Self` names the type being declared.
- A struct cannot contain itself except through a pointer or slice. There is no inheritance.

### 7.2 Enums

```crucio
pub enum Color : uint8 { Red = 1, Green, Blue }

pub enum Shape
{
    Circle(float32 radius),
    Rect(float32 width, float32 height),
    Empty,

    pub float32 area(*self)
    {
        return switch (*self)
        {
            .Circle(r) => math.pi * r * r,
            .Rect(w, h) => w * h,
            .Empty => 0,
        };
    }
}
```

`.Red` is enough where the type is known; otherwise write `Color.Red`. An integer type after `:` fixes the size, and only enums without data may have one.

### 7.3 Unions

```crucio
union Bits
{
    uint32 whole;
    [4]uint8 bytes;
}
```

A `union` stores its fields in the same memory, as in C. A literal gives one of the fields a value, and the rest of the memory is zero. Setting a field is safe, and reading one is unsafe. A union has no methods, and cannot hold resources. Use an enum with data for everything else.

### 7.4 Interfaces

```crucio
pub enum WriteError { Closed, Full }

pub interface Writer
{
    WriteError!usize write(*var self, []uint8 bytes);
}

struct Counter : Writer
{
    usize total;

    WriteError!usize write(*var self, []uint8 bytes)
    {
        self.total += bytes.length;
        return bytes.length;
    }
}

void saveTo(*var Writer writer, []uint8 data)
{
    _ = writer.write(data) catch (_) 0;
}
```

- A type lists its interfaces after `:` and must have every method with the same signature. `Self` in an interface is the type that declares it.
- An interface can include others, as in `interface Stream : Writer, Reader { ... }`, and can have generic parameters.
- `*Writer` and `*var Writer` accept any type that declares `Writer`. The method is chosen while the program runs, and the pointer is two words wide. An interface cannot be used as a value without a pointer. A method that takes no pointer to `self`, or that names `Self` elsewhere in its signature, can be used only by generic code.
- Built-in types declare the standard interfaces that fit them, such as `Ordered`, `Hashable` and `Formattable`.

These need no import:

| Interface | Which types have it |
| --- | --- |
| `Copyable` | All types except resources, without declaring it |
| `Equatable` | All types that `==` works on, without declaring it |
| `Ordered` | Numbers and characters, and types that declare it and have `bool isLessThan(*self, *Self other)`. It includes `Copyable` |
| `Number` | All numbers. It includes `Ordered` and `Equatable` |
| `Integer`, `Real` | Numbers without and with a fraction. Both include `Number` |
| `Iterable<Item>` | Types that declare it, for [loops](#5-statements) |
| `Formattable` | Everything that can stand in a text, see [Text formatting](#text-formatting) |

### 7.5 Aliases

```crucio
type Vec3 = vector<float32, 3>;
type Handler = void(*Event);
```

An alias is another name for the same type.

## 8. Errors and cleanup

### 8.1 Errors

```crucio
enum ParseError
{
    Empty,
    BadDigit(usize position),
}

ParseError!int32 parseNumber(string text)
{
    if (text.length == 0) { fail .Empty; }
    var int32 value = 0;
    for (i, c in text)
    {
        if (c < '0' || c > '9') { fail .BadDigit(i); }
        value = value * 10 + cast<int32>(c - '0');
    }
    return value;
}

!int32 sum(string a, string b)
{
    return try parseNumber(a) + try parseNumber(b);
}
```

- Any enum can be an error type. `fail` leaves the function with an error, and `return` with a value.
- `try x` gives the value of `x`, or leaves the function with its error.
- `x catch (e) y` gives `y` on an error, and `e` is the error. `y` may also leave the function or loop, as in `x catch (_) return` or `x catch (e) fail .Broken(e)`, or be a block that does.
- An error must be handled: a call that can fail is not a statement of its own. `_ = f();` ignores its error on purpose.
- `!T` collects the errors the function can produce. If they come from several enums, `e` has the values of all of them, so one `switch` handles them all. A name that two of the enums share needs `else`.
- A function type, interface method or recursive function must name its error type.
- Errors are ordinary return values. There are no exceptions.

The result of `c - '0'` for two characters of the same type is the integer of the same width.

### 8.2 defer and errdefer

```crucio
!Image loadImage(string path)
{
    val file = try files.openForReading(path);
    defer file.close();

    var image = try Image.create(file.size());
    errdefer image.release();

    try file.readInto(image.bytes());
    return image;
}
```

`defer` runs its call or block when the scope ends for any reason. `errdefer` runs only when the scope is left by `fail` or `try`. They run in reverse order. Neither may contain `return`, `fail`, `try`, or a `break` out of it. A trap does not run them.

### 8.3 Resources

```crucio
pub resource struct File
{
    int32 handle;

    pub void close(self)
    {
        os.closeHandle(self.handle);
    }
}
```

A `resource` value is moved and never copied. On every path it must be used up exactly once, in one of these ways:

- a method that takes `self`, such as `close`, directly or through `defer`
- `return`
- passing it by value to a function, or storing it in another resource

Forgetting it, using it after it is gone, or using it up twice is an error. That holds for every way through a function, so also for `return`, `break`, `try` and errors. A struct or enum that contains a resource must be a resource itself, and a generic one is a resource when its arguments make it one. Inside a method that takes `self`, reading the plain fields uses the value up, and each field that is a resource must be used up on its own.

A resource cannot be moved out of a field, an array or a pointer, because that would leave a hole. `replaceValue(&var place, value)` puts another value there and returns the old one:

```crucio-statements
replaceValue(&var server.log, newLog).close();
```

A `switch` that gives the data of a variant a name moves it out of the enum. In `unsafe`, resources can be moved from anywhere, and `_ = value` forgets one.

`errdefer` releases a resource only on the error paths, so the value must still be used up on the others.

## 9. Memory safety

### 9.1 What is guaranteed

| Mistake | Outcome |
| --- | --- |
| Null dereference, uninitialized read | Error |
| Ignored error, missed `switch` case | Error |
| Pointer to a local that outlives it | Error |
| Resource leaked, released twice, or used after release | Error |
| Index out of range, overflow, bad cast, division by zero | Trap |
| Use after free through another pointer or slice | **Not prevented.** The debug allocator catches most cases |
| Enum given another value through a second pointer, while a `switch` arm holds a pointer into it | **Not prevented** |
| Data race | **Not prevented.** [`--find-races`](#178-finding-data-races) finds them |
| Leaked memory held through a plain pointer | **Not prevented.** The debug allocator reports it |

### 9.2 Scoped pointers

A pointer, slice or capturing function is *scoped* when it is derived from the address of a local, or from a parameter. These rules apply:

1. A scoped value cannot be stored in a global, on the heap, or in a variable that lives longer than its source.
2. A scoped value from a local cannot be returned.
3. A value returned from a call is scoped to the shortest-lived of the scoped arguments, if its type can hold a pointer. An argument that is the address of a variable counts by what that variable points to, when the result has no type that could point into the variable. So the parts that an iterator gives live as long as the text it goes over. This is not done for resources, whose memory ends with them.
4. A struct that holds a scoped value is scoped too.
5. Storing through a parameter counts as storing somewhere longer-lived. Only what was read through the same parameter can be stored there again, so `items[0] = items[1]` works.
6. A pointer that is read through a scoped pointer is scoped too, because the caller may have put the address of a local there.
7. In generic code, these rules apply to the types that each use fills in. A `swap<int32>` is fine where a `swap<*int32>` is an error.

`@escapes` marks the places where only values that are not scoped are allowed. In return, what is read from them is not scoped:

- before a parameter, for a function that keeps the pointer it is given
- before a field, for a struct that owns memory on the heap
- before a function, for a result that does not depend on the arguments

```crucio
struct Node
{
    int32 value;
    @escapes ?*var Node next;
}
struct List
{
    @escapes ?*var Node first;

    void push(*var self, @escapes *var Node node)
    {
        node.next = self.first;
        self.first = node;
    }
    @escapes ?*var Node top(*self) { return self.first; }
}
```

Using a function with such a parameter as a value is `unsafe`, because its type does not show it.

The check looks at one function at a time and never needs lifetime names. It is conservative, so it rejects some programs that would be correct.

### 9.3 unsafe

```crucio-statements
val raw = unsafe offset(start, 3);
unsafe
{
    memory.copy(target, source, count);
}
```

`unsafe` allows pointer arithmetic, `bitCast`, `uninitialized`, reading unions, casting away read-only access, dereferencing `*void` after a cast, and calling functions marked `unsafe`. C functions that take or return pointers, or take `...`, are `unsafe` to call, whether imported or declared by hand. Using any of these functions as a value needs `unsafe` too, because its type no longer shows the danger. Inside, a scoped value can also be stored, or returned from a function with `@escapes`, where the compiler cannot prove that it is safe. A pointer to a local can never be returned. All other checks stay active.

### 9.4 Build modes

| Mode | Optimized | Traps | Extra |
| --- | --- | --- | --- |
| `debug` | No | Yes | Debug allocator, uninitialized memory filled with a pattern |
| `release-safe` | Yes | Yes | None |
| `release-fast` | Yes | No | None |

Errors are the same in every mode.

## 10. Generics

```crucio
T max<T : Ordered>(T a, T b)
{
    return if (a.isLessThan(&b)) b else a;
}

struct Buffer<T, usize size>
{
    [size]T items;
    usize count = 0;
}
```

```crucio-statements
val largest = max(3, 7);
Buffer<int32, 64> buffer = createBuffer();
```

- A generic parameter is a type, or a value known at compile time.
- Type arguments are worked out from the call where possible: from the arguments, then from the type that the result must have. Otherwise write them, as in `max<int64>(3, 7)`.
- Methods can have generic parameters of their own. `Buffer<int32, 64>.create()` calls a function of a generic type.
- `T : A + B` requires both interfaces. The body may use only what those interfaces promise, plus moving and taking addresses, so it is checked once and callers see errors at their own call.
- Numbers in generic code can be used like this:

```crucio
T average<T : Real>([]T items)
{
    var T total = 0;
    for (item in items) { total += item; }
    return total / cast<T>(items.length);
}
```

  `Number` allows the arithmetic operators, comparisons, `cast` and literals from 0 to 127, which every number type holds. `Integer` adds the bit operators, shifts, the wrapping operators, ranges and `truncate`. `Real` adds literals with a fraction and unary `-`.
- Without `Copyable`, a value of type `T` is treated as a resource. All types except resources declare `Copyable`.
- Each set of arguments is compiled separately. A method of a generic type is compiled only where it is used, so `compileError` in one reports only programs that call it.
- A value parameter is an integer, a `bool` or a character. A value argument is a literal or the name of a compile-time value.

`f(a < b, c > (d))` could be two comparisons or a call to `a<b, c>`. In an expression, `a<b, c>` is read as a generic when the next token is one of `(` `)` `.` `,` `;` `]` `}`, and as comparisons otherwise. If `a` turns out not to be generic, the error suggests parentheses around the comparisons.

## 11. Compile time

```crucio-statements
comptime val table = buildTable();
val mask = comptime computeMask(12);

comptime if (target.operatingSystem == .Windows)
{
    useConsoleApi();
}

comptime for (field in typeInfo<T>().fields)
{
    console.printLine("{field.name} = {*field.pointerIn(&value)}");
}
```

- `comptime` before a value forces evaluation while compiling. Globals, array sizes, enum values and generic arguments are always evaluated this way.
- Any function can run at compile time if it does not call C, use `bitCast` or assembly, or touch the outside world. Loops, recursion, pointers and heap memory all work. Memory allocated at compile time may stay in the program as constant data.
- A trap at compile time is an error with the call trace.
- `comptime val` names a value for the rest of the block, and other compile-time code there can use it. A `comptime { ... }` block runs while compiling, inside a function or outside of all functions.
- `comptime if` drops the branch that is not taken. It must parse, and its names are not checked. If the branch that is taken leaves the block, the rest of the block is dropped as well.
- `comptime for` repeats its body for each element of a range, array or slice. The element is a constant, so the body can use other types each time. `break` and `continue` do not work in it.
- The sizes, layouts and arithmetic are those of the target, so building for another system gives the same result.
- There is no access to the network, clock, environment or files, except `embed("path")` for files inside the project. The path starts at the folder of the first file, and in a package at its source folder. A step limit stops endless loops, and `@stepLimit(n)` raises it.

| Function | Gives |
| --- | --- |
| `sizeOf<T>()`, `alignOf<T>()` | Size and alignment in bytes, as `usize` |
| `typeInfo<T>()` | A `TypeInfo` with `kind`, `name`, `size`, `alignment`, the `fields` of a struct and the `variants` of an enum |
| `typeName<T>()` | The name as a `string` |
| `embed("path")` | A file's bytes |
| `compileError("text")` | Stops compilation with a message, if this code is not dropped |

`target.operatingSystem`, `target.architecture` and `target.buildMode` tell what the program is built for: `.Linux`, `.MacOs` or `.Windows`; `.X64` or `.Arm64`; `.Debug`, `.ReleaseSafe` or `.ReleaseFast`. For Android, `target.operatingSystem` is `.Linux`, which it is built on, and `target.isAndroid` is true.

Each of the `fields` has a `name`, `typeName`, `offset` and `isPublic`. In a `comptime for`, `field.Type` is its type, and `field.pointerIn(&value)` is a pointer to that field of `value`. Each of the `variants` has a `name`, `number` and `dataCount`.

A compile-time function can also build or choose a type. Its return type is `Type`, which exists only at compile time.

```crucio
Type pairOf<A, B>()
{
    return struct { A first; B second; };
}

type IntAndFlag = comptime pairOf<int32, bool>();
```

- Such a function returns the name of a type, or a struct without a name. That struct can have methods and defaults like any other, and can use the generic parameters of the function. The same arguments give the same type each time.
- It can be called in `type Name = comptime ...;`, also with generic parameters as in `type Pair<A, B> = comptime pairOf<A, B>();`, and by other functions that return `Type`.
- Generic code whose types depend on such a choice is checked for each set of arguments instead of once.

There are no text macros.

## 12. Text and the standard library

### Text formatting

```crucio-statements
console.printLine("{name} is {age} years old");
console.printLine("Total: {price * count:.2}");
console.printLine("A literal brace: {{");
```

A string literal passed where the type `Format` is wanted is read as a text with values. The expressions in braces are checked like any other code. `{{` and `}}` stand for braces. Everywhere else, braces in a string are ordinary characters.

An expression in a text cannot have quotes or escapes, because those would end the string. A string between `"""` can hold them.

After `:` come, in this order and all optional:

| Option | Meaning | For |
| --- | --- | --- |
| `<`, `^` or `>` | Left, center or right. Without it, numbers stand on the right and everything else on the left | Everything |
| A number | The width that is filled with spaces. A longer text is not cut | Everything |
| `.` and a number | How many digits come after the point | Numbers with a fraction |
| `x` or `b` | Hexadecimal or binary | Whole numbers |
| `e` | With an exponent, such as `1.5e+03` | Numbers with a fraction |

Without a precision, a number with a fraction gets as few digits as it takes to read the same number back. With one, it is rounded exactly, and a half goes to the even digit.

These can stand in a text: numbers except `float128`, characters, `bool`, strings, enums without data, other values of type `Format`, which take no options, optionals of all these, which give `null` if they are empty, and types that declare `Formattable`:

```crucio
struct Point : Formattable
{
    int32 x;
    int32 y;

    void format(*self, *var TextWriter writer, FormatOptions options)
    {
        Format text = "({self.x}, {self.y})";
        text.writeTo(writer);
    }
}
```

A `Format` holds pointers to the values in it and allocates nothing. It is written when `writeTo` is called, and can be kept as long as those values. A value that the text itself makes, such as `{x + 1}`, lives until the end of the block around the statement. The destination is a `*var TextWriter`, which any type can be that has `void writeText(*var self, string text)`.

`writePadded(writer, text, options, .Left)` applies a width and an alignment, for a `format` method that wants to respect them. `enumValueName(value)` gives the name of an enum value.

### Modules for text

Names in the standard library are whole words that say what something does.

| In `std.console` | |
| --- | --- |
| `printLine(text)` | Writes a line to the output of the program. A line ends with `\n` on every system |
| `print(text)` | Writes without starting a new line after it |
| `printErrorLine(text)` | Writes a line where programs report problems |
| `readLine()` | The next line of the input as a `TextBuilder`, or `null` at the end |

| In `std.textBuffers` | |
| --- | --- |
| `formatIntoBuffer(buffer, text)` | Puts a text together in a `[]var char8`, and returns it, or `null` if it does not fit |
| `TextBufferWriter.fromBuffer(buffer)` | A `TextWriter` for such a buffer, with `writtenText()` and `isIncomplete()` |

`std.texts` works with text in UTF-8. Positions and lengths count bytes. What it returns is a part of the text it was given, and nothing is allocated.

| In `std.texts` | |
| --- | --- |
| `contains`, `startsWith`, `endsWith`, `positionOf`, `lastPositionOf` | Searching. A position is `null` when the text is not there |
| `trimSpaces`, `trimSpacesAtStart`, `trimSpacesAtEnd` | Without the spaces and ends of lines around it |
| `split(text, separator)`, `splitLines(text)`, `splitWords(text)` | Iterators for a loop |
| `splitAtFirst(text, separator)`, `splitAtLast` | The text `before` and `after` a separator, or `null` |
| `charactersOf(text)`, `isUtf8(text)` | The code points, as `char32`. Wrong bytes give U+FFFD |
| `readInteger<T>(text)`, `readIntegerWithBase<T>(text, base)`, `readReal<T>(text)` | Numbers. The error is `.Empty`, `.WrongCharacter(position)` or `.TooLarge` |
| `comesBefore(first, second)`, `isEqualIgnoringAsciiCase` | Comparing |
| `isSpace`, `isAsciiDigit`, `isAsciiLetter`, `toAsciiLowercase`, `toAsciiUppercase` | For one `char8` |
| `TextBuilder` | A text that grows, with `append("{x}")`, `appendJoined(texts, separator)`, `appendReplaced(text, wanted, replacement)`, `text()` and `release()` |

```crucio-statements
for (line in texts.splitLines(settings))
{
    val setting = texts.splitAtFirst(line, "=") ?? continue;
    if (texts.trimSpaces(setting.before) == "width")
    {
        width = try texts.readInteger<int32>(texts.trimSpaces(setting.after));
    }
}
```

`TextList` holds copies of any number of texts, with `append`, `removeAt`, `items` and `count`. `bytesOf(text)` and `textFromBytes(bytes)` use the same memory as `[]uint8` and as `string`.

### Files and folders

```crucio
import std.files;
import std.texts;

files.FileError!usize countLines(string path)
{
    val text = try files.readTextFile(path);
    defer text.release();
    var usize count = 0;
    for (_ in texts.splitLines(text.text())) { count += 1; }
    return count;
}
```

| In `std.files` | |
| --- | --- |
| `readTextFile(path)`, `readBinaryFile(path)` | All of a file, as a `TextBuilder` or a `List<uint8>` |
| `writeTextFile(path, text)`, `writeBinaryFile(path, bytes)` | Create a file, or replace what is in it |
| `openForReading`, `openForWriting`, `openForAppending`, `openForChanging`, `createNewFile` | A `File` with `readBytes`, `writeBytes`, `writeText`, `position`, `moveTo`, `size`, `writeToDisk` and `close` |
| `FileWriter.forFile(&var file)` | Collects small pieces of text. `append("{x}")` adds one, and `finish()` at the end tells whether writing worked |
| `informationAbout(path)`, `exists`, `isFile`, `isFolder` | The `kind`, the `size`, and when it was `changedAt` |
| `readFolder(path)` | What is in a folder, sorted, with a `name` and `kind` for each of the `entries()` |
| `createFolder`, `createFolders`, `deleteEmptyFolder`, `deleteFolderWithContents`, `deleteFile`, `move`, `copyFile`, `currentFolder` | |
| `fileNameOf`, `folderOf`, `extensionOf`, `withoutExtension`, `isAbsolutePath`, `appendPath` | Work with paths as text |

- Paths are UTF-8 on every system, `/` separates their parts, and they have less than 4096 bytes.
- A `FileError` is `.NotFound`, `.NotAllowed`, `.AlreadyExists`, `.IsFolder`, `.NotAFolder`, `.NotEmpty`, `.NoSpace`, `.InUse`, `.WrongName` or `.Other(code)`.

### Time

Times and durations are `int64` numbers of nanoseconds, so `5 * time.second` is five seconds.

| In `std.time` | |
| --- | --- |
| `currentTime()` | The time since the start of 1970 |
| `steadyTime()` | For measuring. It never goes back |
| `sleepFor(duration)` | Waits |
| `DateAndTime.fromTime(time)`, `fromTimeHere(time)` | The date in UTC, or where the user is. It has `toTime()` and `weekday()`, and looks like `2026-12-22 23:33:21` in a text |
| `microsecond`, `millisecond`, `second`, `minute`, `hour`, `day` | |

### Programs

| In `std.processes` | |
| --- | --- |
| `programArguments()` | What was written behind the name of the program, as a `TextList` |
| `environmentVariable(name)` | Its value, or `null` |
| `exitProgram(code)` | Ends the program without running what `defer` says |
| `runProgram(command)` | Runs another program and gives its exit code. `command` has its name and its arguments as separate texts, and no shell reads them |
| `runProgramForOutput(command)` | The same, and keeps what it writes as `output()` |
| `startProgram(command, options)` | Starts a program and does not wait for it. The options connect its input and output to this program, and say in which folder it works. It has `input`, `output`, `closeInput()`, `stop()` and `waitForEnd()` |

### JSON

```crucio-statements
val document = try json.readJson(text);
defer document.release();
val city = document.root().member("address").member("city").text() ?? "unknown";
for (year in document.root().member("years").items()) { use(year.integer() ?? 0); }
```

`std.json` reads a text into a `JsonDocument`. Asking a value for something that it does not have gives one that is missing, and `text()`, `integer()`, `number()` and `boolean()` give `null` if a value is something else. `JsonWriter` writes JSON into a `TextBuilder`.

### Mathematics

| In `std.mathematics` | |
| --- | --- |
| `minimumOf`, `maximumOf`, `limitToRange`, `absoluteValueOf` | For all numbers |
| `tryAdd`, `trySubtract`, `tryMultiply`, `tryCast<T>` | The result, or `null` if it does not fit |
| `smallestValue<T>()`, `largestValue<T>()`, `isSigned<T>()` | About integer types |
| `divideRoundingDown`, `remainderRoundingDown`, `integerPowerOf`, `greatestCommonDivisor` | |
| `countOneBits`, `countLeadingZeroBits`, `countTrailingZeroBits` | |
| `squareRootOf`, `cubeRootOf`, `powerOf`, `exponentialOf`, `naturalLogarithmOf`, `binaryLogarithmOf`, `decimalLogarithmOf` | |
| `sineOf`, `cosineOf`, `tangentOf`, `arcSineOf`, `arcCosineOf`, `arcTangentOf`, `angleOfPoint(x, y)`, `distanceOfPoint(x, y)` | Angles are in radians. `radiansFromDegrees` and `degreesFromRadians` convert |
| `roundDown`, `roundUp`, `roundToNearest`, `roundTowardZero` | The result is still a number with a fraction |
| `isNotANumber`, `isFinite`, `infinity<T>()`, `notANumber<T>()` | |
| `pi`, `eulerNumber` | |

All of these also run while compiling. Results of functions such as `sineOf` may differ there in the last digit, because each system calculates them in its own way.

| In `std.operatingSystem` | |
| --- | --- |
| `writeTextToFile(fileNumber, text)` | Writes to an open file, such as `standardOutput` or `standardErrorOutput`. Returns whether that worked |
| `ZeroEndedText`, `WideText` | A text as the functions of C and of Windows want it |
| `lastSystemError()` | Why the last call to the system failed, as a `SystemError`. In a text it is written in words, such as `it does not exist` |

### Lists, maps and sets

```crucio
import std.collections;
import std.console;

int32 countWords(@escapes []string words)
{
    var counts = collections.Map<string, int32>.create();
    defer counts.release();
    for (word in words)
    {
        *counts.getOrAdd(word, 0) += 1;
    }
    for (i, word in counts.keys())
    {
        console.printLine("{word}: {counts.values()[i]}");
    }
    return cast<int32>(counts.count());
}
```

`words` has `@escapes` because the map keeps the words as keys.

`List<T>`, `Map<K, V>` and `Set<T>` are resources, so the compiler makes sure that each is released. They work while compiling too.

| `List<T>` | |
| --- | --- |
| `append(value)`, `insertAt(index, value)` | Add a value |
| `removeAt(index)`, `removeLast()` | Take one out and return it. `removeLast` gives `null` for an empty list |
| `removeAtUnordered(index)` | The same, but puts the last value in the gap, which is faster |
| `items()`, `mutableItems()` | All values as a slice |
| `count()`, `isEmpty()`, `capacity()` | |
| `makeRoomFor(count)` | Gets memory for that many more values at once |
| `takeItems()` | Turns the list into a slice. While compiling, that can stay in the program as a constant |

| `Map<K, V>` | |
| --- | --- |
| `set(key, value)` | Adds the key, or changes its value |
| `get(key)` | The value, or `null` |
| `getOrAdd(key, value)` | A pointer to the value, which is added if there is none |
| `pointerTo(key)`, `mutablePointerTo(key)` | A pointer to the value, or `null` |
| `replace(key, value)` | Like `set`, and returns the value that was there |
| `remove(key)`, `contains(key)` | |
| `keys()`, `values()`, `mutableValues()` | Slices in the same order |

`Set<T>` has `add`, `remove`, `contains` and `items`. `add` returns whether the value is new.

- Keys can be integers, characters, `bool`, strings, enums without data, pointers, and structs of these. A map does not copy the text of a string.
- Keys keep the order in which they were added. Removing one puts the last key in its place.
- The values may move when something is added, so a pointer or slice from before must not be used after that. Debug builds find most such mistakes, but nothing prevents them.
- What is stored must live always, as with `@escapes` in 9.2. A list of pointers cannot hold the address of a local.
- All of them have `clear` and `release`. When the values are resources, `clearEach` and `releaseEach` take a function that gets each value:

```crucio-statements
defer files.releaseEach(void(File file) { file.close(); });
```

- `sortItems(items)` sorts a `[]var T`, `sortItemsBy(items, comesBefore)` does it in another order, and `reverseItems`, `swapItems`, `positionOfItem` and `positionInSortedItems` work on slices as well. Items that are equal keep their order.

```crucio-statements
collections.sortItemsBy(people.mutableItems(), bool(*Person a, *Person b) { return a.age < b.age; });
```

- When there is no more memory, the program stops. `tryMakeRoomFor(count)` of a list returns `false` instead, and after it returned `true` that many values can be added.

### Vectors in the library

`std.vectors` has functions for vectors.

| Function | Gives |
| --- | --- |
| `sumOfElements(v)`, `productOfElements(v)`, `smallestElement(v)`, `largestElement(v)` | One number |
| `areEqual(a, b)`, `areLess(a, b)`, `areLessOrEqual(a, b)` | A vector of bools |
| `isAnyTrue(b)`, `areAllTrue(b)`, `countTrue(b)` | What a vector of bools holds |
| `chooseElements(b, x, y)` | Elements of `x` where `b` is true, and of `y` elsewhere |
| `smallerElements(a, b)`, `largerElements(a, b)` | The smaller or larger one of each two elements |
| `elementsAt(v, [2, 0])` | The elements at these positions |
| `readVector(items, start)`, `writeVector(v, items, start)` | Elements of a slice |
| `dotProduct(a, b)`, `crossProduct(a, b)`, `vectorLength(v)`, `withLengthOne(v)` | Geometry |

### Memory

`std.memory` is for types that manage memory themselves. An allocator is anything that declares `Allocator`:

```crucio
pub interface Allocator
{
    ?*var void allocateBytes(*var self, usize size, usize alignment);
    void releaseBytes(*var self, *var void memory, usize size, usize alignment);
}
```

Everything uses `defaultAllocator()` unless it is made with `createWithAllocator(&var allocator)`. An object made that way cannot outlive its allocator.

| Allocator | |
| --- | --- |
| `defaultAllocator()` | The memory of the C library. In debug builds it also stops the program when memory is released twice, or written to after its end or its release, and lists what was never released when the program ends |
| `ArenaAllocator` | Releases everything at once, with its own `release` |
| `BufferAllocator` | Uses a `[]var uint8`, such as an array on the stack |

`allocateItems<T>(allocator, count)`, `tryAllocateItems` and `releaseItems` give typed memory. They are `unsafe`, because the items are not set, and nothing makes sure that they are released.

## 13. Modules

```crucio
import std.console;
import std.collections as collections;
import app.model.user;

pub import app.shared.colors;
```

- `import app.model.user;` loads `app/model/user.cru` and makes `user` available. `as` changes the name. The path starts at the source folder of the project, or at the folder of the file that is built when there is no project. If the first name is that of a [package](#173-packages), the rest is a path in the package.
- Everything is private to its module unless marked `pub`. This includes fields and methods. The methods that an interface of the type asks for are as public as the type, with or without `pub`.
- `pub import` also passes the module on to importers.
- Modules may import each other. Unused imports are a warning.

## 14. C and C++

```crucio
import c "SDL3/SDL.h" as sdl;

extern "C" int32 puts(*char8 text);
extern "C" int32 printf(*char8 format, ...);

pub extern "C" int32 crucioAdd(int32 a, int32 b)
{
    return a + b;
}
```

- `import c` reads a header with the built-in Clang. Functions, variables, structs, unions, enums, typedefs and macros with a constant value become available under the given name, with their comments.
- The header is looked for next to the file that imports it, then in the folders given with `-I`, then where the system has its headers. All headers of a program are read together, so a type that two of them mention is the same type.
- A constant from C fits itself to the code around it, as a literal does.
- A struct literal may leave out any field of a C struct, which is then zero. Only a field marked non-null must be given.
- Reading a field of a C union is `unsafe`. Setting one is not.
- A struct that a header only declares, such as many handles, can be used only behind a pointer.
- `extern "C"` without a body declares a C function, and with a body makes a Crucio function callable from C. In an `extern "C" { ... }` block, variables work the same way: without a value C has it, and with one Crucio does.
- Structs, unions and vectors go to and from C by value as well, also through function pointers and in place of `...`. An array goes only inside a struct, as in C. C has no type for slices, results, enums with data and optionals other than those of pointers, so a function that C calls cannot have them.
- Vector types such as `__m128` are the vectors of 2.3. The intrinsics that are functions can be called. Those that are macros cannot.
- A bit-field is a field like others, except that it has no address. Storing a number that does not fit in its bits stops the program in the modes with checks.
- Function-like macros, bit-field addresses and inline assembly are not imported. Using such a name gives an error that says why.
- C++ headers are not read in the first version, except for what they declare as `extern "C"`. `.c`, `.cpp` and `.m` files can be compiled into the same program.

| C | Crucio |
| --- | --- |
| `int`, `long` and similar | The integer type of that size on the target |
| `size_t`, `uintptr_t` | `usize` |
| `ptrdiff_t`, `ssize_t`, `intptr_t` | `isize` |
| `char` | `char8` |
| `const T*` | `?*T`, or `*T` when marked non-null |
| `T*` | `?*var T`, or `*var T` when marked non-null |
| `void*` | `?*var void` |
| `R (*)(A)` | `?(R(A))` |
| `T __attribute__((vector_size(n)))` | `vector<T, count>` |
| `enum E` | An integer alias, with its values as constants, because C allows any value |

## 15. Threads

Threads are a part of the library and not of the language.

```crucio
import std.console;
import std.threads;

void main()
{
    var squares = [cast<uint64>(0); 1000];
    threads.runForEachIndex(squares.length, void(usize i) { squares[i] = i * i; });
    console.printLine("{squares[999]}");
}
```

| In `std.threads` | |
| --- | --- |
| `runForEachIndex(count, work)`, `runForEachItem<T>(items, work)` | Call a function many times on all processors, and return when all calls are done. The function can use the variables around it |
| `startThread(data, work)` | Calls `work(data)` on a new thread. `thread.waitForEnd()` must follow. The data is `@escapes`, so locals cannot be shared by accident |
| `Guarded<T>` | A value that only one thread can use at a time: `total.use(void(*var int32 value) { *value += 1; })` |
| `Lock` | `take()`, `tryTake()` and `giveBack()`, for `defer lock.giveBack();` |
| `Signal` | Lets a thread wait for a change: `waitWith(&var lock)`, `wakeOne()` and `wakeAll()` |
| `processorCount()` | |

`std.atomics` has `Atomic<T>` for integers, `bool`, characters, pointers and enums without data. It has `load`, `store`, `exchange` and `exchangeIfEqual`, and there are `addAtomically` and `subtractAtomically` for integers. Those keep one order that all threads agree on. The ones with `Unordered` or `AfterOthers` in the name promise less and are faster.

- The memory model is that of C++20. Access to the same data from two threads, without a lock or an atomic, is undefined behavior if one of them writes.
- A `Lock`, `Signal` or `Guarded` must not move while it is used. Keep it in a global, or in memory from the heap.
- A trap on any thread ends the whole program.

## 16. Tests

```crucio
int32 add(int32 a, int32 b) { return a + b; }

test "add works"
{
    expect(add(2, 3) == 5);
}
```

`crucio test app.cru` runs the `test` blocks in a file and in everything it imports. `crucio test app.cru add` runs only those with "add" in their name. Other builds check the tests for errors, and leave them out of the program.

- `expect` takes a condition. If that is false, it shows where that was and both sides of a comparison, and the test goes on. It is built in, for modules with a `test`, and functions that tests call can use it as well.
- A test is like a function that returns `!void`, so it can use `try`. It fails if it ends with an error, if an `expect` in it was false, if it stops the program, or if it does not release all memory in a debug build. The other tests still run.
- The exit code is 0 if all tests are good.

## 17. Programs and projects

A program starts at `main`, which takes no parameters (see `programArguments` in [Programs](#programs)) and returns `void`, `int32` or `!void`. If `main` ends with an error, its name is printed and the exit code is 1.

```crucio
import std.console;

void main()
{
    console.printLine("Hello, world");
}
```

Larger programs are projects. `crucio create game` makes one:

| File | |
| --- | --- |
| `project.cru` | What the project is called, what it builds and what it needs |
| `source/main.cru` | The program |
| `build` | Everything that is made, such as `build/debug/game` |
| `project.lock` | The exact versions of its packages, if it has any |

With `--kind static-library` or `--kind shared-library`, it makes a library, which other projects can import by its name.

Below that folder, `crucio build`, `crucio run`, `crucio test` and `crucio check` need no files. `crucio build first second` builds only these outputs, and `crucio run first` starts that program.

```crucio
Project project = Project
{
    name = "game",
    version = "1.2.0",
    outputs = [
        Output { name = "game", libraries = ["SDL3"] },
        Output { name = "server", source = "source/server.cru" },
        Output { name = "engine", kind = .StaticLibrary },
    ],
    files = if (target.operatingSystem == .Windows) ["c/windows.c"] else ["c/unix.c"],
    includeFolders = ["c/include"],
    targets = ["x86_64-linux", "x86_64-windows"],
};
```

- The file has only values, one of which is called `project`. `Project`, `Output`, `OutputKind` and `Dependency` are known there without an import, and `library/std/projects.cru` describes all their fields.
- Conditions on `target` are allowed. Calls and imports are not, so opening a project never runs its code.
- Paths start at the folder of the project. A project without `outputs` builds one program that has its name. A program starts with `source/main.cru`, and everything else with a file that has the name of the output, unless `source` says otherwise.
- With `targets`, one command builds the outputs for all of them. They go to `build/x86_64-linux/debug` and similar then.
- `files` can be C, C++ and Objective-C files, object files and libraries.
- C files are compiled on all processors at once. The results stay in the user's folder for such files, for all projects, until a file that went into them changes or nobody used them for 30 days. Warnings about C files of packages are not shown.
- Objective-C files (`.m`, and `.mm` together with C++) are compiled with automatic reference counting. They need Apple's headers, and `libraries = ["objc"]`.
- `frameworks = ["Cocoa"]` links frameworks of macOS, for the project or for one output. Other systems skip them.
- An output with `hasConsole = false` does not open a console on Windows. That is for programs with windows of their own.

### 17.1 What a build produces

| Kind | `--kind` | Linux | macOS | Windows |
| --- | --- | --- | --- | --- |
| Executable | `executable` | `app` | `app` | `app.exe` |
| Static library | `static-library` | `libapp.a` | `libapp.a` | `app.lib` |
| Shared library | `shared-library` | `libapp.so` | `libapp.dylib` | `app.dll` and its import library |
| Object file | `object` | `app.o` | `app.o` | `app.obj` |

```
crucio build --kind static-library app.cru
crucio build --kind shared-library --mode release-fast -o build/libapp.so app.cru table.c
```

- A library exports only what is marked `pub extern "C"`. Everything else in it is hidden, so two libraries can use the same names inside.
- Building a library also writes a C header for those functions, such as `app.h` next to `libapp.a`, or where `--header` says. It works in C and in C++, and keeps comments that start with `///`.
- An exported function can use every type that C has, as [C and C++](#14-c-and-c) says.
- C sees the fields of a struct if it gets one by value, or if all of them are `pub` and have types that C knows. Any other struct, and an enum with data, is only a name there, which C can keep a pointer to. An enum without data is an integer type, and its values are constants such as `Color_Red`.
- A static library can contain object files and compiled C files, but no other libraries. Those are named where the program is linked. A shared library shows a function of a C file only if that file marks it for export.
- A trap inside a library stops the whole program, as it does anywhere else.
- Crucio projects use each other as source and not as compiled libraries. The layout of generics, errors and optionals across compiled files is not promised to stay the same between compiler versions.

### 17.2 Cross-compiling

Every compiler can build for every target. None needs a separate download:

```
crucio build --target aarch64-linux
crucio build --target x86_64-windows --kind shared-library
```

The first targets are `x86_64` and `aarch64`, each for `linux`, `macos`, `windows` and `android`. The project file can list several, and one command then builds them all.

- Compile-time code sees the target's sizes, layout and `target` value, never those of the machine that is building.
- Programs need no files of the target's system. If there are none, or with `--self-contained`, the compiler uses what it brings along:

| Target | What programs are linked with | What they need where they run |
|---|---|---|
| Linux | musl, inside of the program | nothing, any Linux works |
| Linux, for shared libraries and with `loadsLibraries` | the names in glibc 2.31 | a Linux with glibc from 2020 or newer |
| Windows | mingw-w64 | Windows 10 or newer |
| macOS | the names in the library of the system | macOS 12 or newer |
| Android | the names in the libraries of the system | Android 10 or newer |

- The compiler compiles musl and mingw-w64 itself the first time they are needed, which takes a few seconds, and keeps the result in the user's folder for such files.
- C files and `import c` work the same way for Linux and Windows, with the headers of musl and mingw-w64. For macOS they need Apple's headers, whose license does not allow shipping them.
- `--sysroot` says where the headers and libraries of a system are, to use those instead. C++ files always need the C++ library of a system.
- Musl is inside of the program, so such a program cannot load libraries of the system while it runs. Code that does so, as SDL does for windows and sound, says `loadsLibraries = true` in its `project.cru`, or `--loads-libraries` without one. This holds for every program that uses the package. The program then uses the glibc of the system where it runs. It comes out the same on every computer that builds it, unless it has C++ files or needs other libraries of the system.
- Android has no programs, only apps that load libraries. So a program becomes `lib<name>.so`, with `main` as a function that the app can call. What it prints goes to the log of the phone, under the name `crucio`. C files get the headers of Android's own C library, OpenGL ES, Vulkan and the rest of its native interface. The app around the library is the work of another tool, such as the one of a game engine.
- Files of a program can also be assembly: `.s`, or `.S` with the preprocessor of C.
- `crucio run` for another target stops after building, unless `--runner` names an emulator. `crucio test` needs one. Longer names of targets, such as `aarch64-unknown-linux-musl`, work as well.

### 17.3 Packages

```crucio
Project project = Project
{
    name = "game",
    dependencies = [
        Dependency { name = "json", git = "https://example.com/json", version = "1.2.0" },
        Dependency { name = "shared", path = "../shared" },
    ],
};
```

- A dependency is a local folder or a Git repository. There is no central registry. Both are projects of their own, with a `project.cru`.
- `version` names a Git tag, such as `1.2.0` or `v1.2.0`. When two packages need the same dependency, the build uses the lowest version that is new enough for both. Versions with different first numbers do not mix, and needing both is an error.
- `project.lock` records the exact commit and a hash of the contents. A build with changed contents stops.
- Building a package never runs its code outside the compile-time interpreter, which cannot reach files or the network.
- `import json.parser;` imports a module from the package `json`, and `import json;` the one that has the name of the package. Inside of it, imports start at its own source folder.
- The `files`, `libraries`, `frameworks`, `includeFolders` and `definitions` of a package go into every program that uses it.
- `crucio test` does not run the tests of packages.

### 17.4 Debug information

`debug` builds contain full debug information: DWARF on Linux and macOS, and PDB on Windows. `--debug-info` adds it to release builds. Existing debuggers can step through Crucio code and show variables, structs, slices, optionals and enums. An enum with data shows its `variant`, and the data of each variant under its name, of which only that one means something. An optional is a `value` and `isPresent`.

`crucio debug-adapter` is the debugger of Crucio itself. It speaks the [Debug Adapter Protocol](https://microsoft.github.io/debug-adapter-protocol/) over its standard input and output, and works in the same way on every system. An editor starts a program with the request `launch`:

| Argument | |
| --- | --- |
| `program` | A Crucio file, or the folder of a project |
| `output` | Which program of the project, if it builds several |
| `args` | A list of what the program gets as its arguments |
| `cwd` | The folder in which it starts |
| `options` | A list of options for the compiler, as after `crucio run`, such as `-lm` |
| `stopOnEntry` | Whether to stop at the first statement |

- The program is always built in debug mode and for this system, with a check in front of each statement of its own modules. That makes it slower than other debug builds. The standard library and C code run as a whole, and a program that runs already cannot be joined.
- Breakpoints can have a condition, a number of hits, and a message to print instead of stopping, in which each `{expression}` becomes its value. A line without a statement moves the breakpoint to the next one that has one.
- Expressions can have names of variables, constants, fields, elements, `cast`, and all operators. They go through pointers and optionals by themselves. Of functions, only `count`, `length`, `isEmpty`, `text` and `items` of the types in the standard library work.
- Numbers, bools, characters, pointers, texts, enums without data and optionals of these can get a new value.
- A failed check, a crash and memory that does not belong to the program stop it as well, with the reason. When one thread stops, each other one waits at its next statement.
- `pause` takes effect at the next statement of the program.
- The request `crucio/input` gives its `text` to the standard input of the program, and closes that if `isLast` is true.

### 17.5 Documentation

`crucio doc` turns the comments of a project into web pages. They have a search, and need no server.

````crucio
// Everything about plants.

import std.console;

/// Something that grows. See `tallest`.
///
/// ```crucio
/// var plant = plants.Plant { height = 3 };
/// plant.grow(2);
/// expect(plant.height == 5);
/// ```
pub struct Plant {
    ...
}
````

- `///` comments are written in Markdown and belong to what comes after them. The `//` comment at the start of a file describes the file.
- Only what is `pub` is on the pages. Names in backticks become links, such as `tallest`, `Plant.height` or `std.console.printLine`.
- `crucio test` also runs the code samples, which start with ```` ```crucio ````, so they stay correct. `expect` works in them, and the file they are in is imported already. A sample with declarations of its own is only compiled. Samples with any other word, or none, are left alone.
- The pages go to `build/documentation`, or to the folder after `-o`. The first page shows the `README.md` of the project.
- `crucio doc plants.cru` does the same for one file and what it imports, and `crucio doc --library` for the standard library. `crucio test --library` runs the samples of the standard library.

### 17.6 Formatting

`crucio format` puts files into the usual style: all Crucio files in the current folder, or those files and folders that it is given. It prints the names of the files that it changed. `--check` changes nothing and fails if there is something to change, and `-` reads one file and prints the result, for editors.

- It changes only spaces and line breaks, so a program means the same afterwards. Where a long line is split is up to the writer.
- Every level is indented by four spaces, and what continues a line by four more. Statements get lines of their own, unless the whole block is in one line. There is never more than one empty line.
- An opening brace has a line of its own, unless its whole block is in one line. With `--same-line-braces` it stays at the end of the line before.
- Comments at the ends of lines that follow each other stay lined up.

### 17.7 Editors

`crucio language-server` helps an editor to understand Crucio, over its standard input and output and with the [Language Server Protocol](https://microsoft.github.io/language-server-protocol/). An editor needs to know only this command, and that the files end with `.cru`.

- Errors and warnings appear while writing, in all files of a project, also in those that are not open.
- Hovering over a name shows its declaration and its documentation, also for names from the standard library and from C headers, and the type of a variable. Types that the compiler worked out are shown next to the names of variables.
- Editors can go to the declaration of a name, its type and what implements it, find all its uses, and change it everywhere. A change that would lead to a new error is refused.
- Suggestions fit the place: the members of a value, the variants of an enum, the names in a module or a C header, the fields of a struct that is being written, or the keywords that can come next, such as `struct` after `pub`. Choosing a module adds its import.
- There are fixes for some errors, such as an import that is missing, a forgotten `try`, the cases that a `switch` lacks, or the fields that a struct still needs.
- It also gives colors, outlines, folding, signatures of functions, and the style of `crucio format`.

Code that the compiler leaves out, such as the other branch of a `comptime if`, is not looked at. So names in it are not found or changed.

### 17.8 Finding data races

`--find-races` makes a program that watches its memory while it runs, and reports when two threads use the same place at the same time and at least one of them writes. It shows both places in the code, and where the thread was started.

```
crucio run --find-races main.cru
```

Such a program is several times slower. This works on Linux only, with the library `libtsan` that comes with GCC, and also watches the C and C++ files of the program.

## 18. Hardware access

### 18.1 Volatile access

`volatileRead(p)` and `volatileWrite(p, value)` happen exactly as often and in the order written. Both are unsafe. There is no volatile type, because only the access is special. The value is a number of up to 64 bits, a character or a pointer.

### 18.2 Inline assembly

```crucio
uint64 readCycles()
{
    var uint32 low = 0;
    var uint32 high = 0;
    unsafe asm("rdtsc") {
        out("eax") low,
        out("edx") high,
    };
    return cast<uint64>(high) << 32 | low;
}

void writePort(uint16 port, uint8 value)
{
    unsafe asm("out {0}, {1}") { in("dx") port, in("al") value, clobber("memory") };
}
```

- `in` reads a value, `out` writes a mutable variable, `inout` does both, and `clobber` names something the code changes.
- The text in brackets is a register, or `"reg"` to let the compiler choose. `{0}` stands for the first operand.
- A value is a number of up to 64 bits, a character, a pointer, or a vector of 8 or 16 bytes. An operand without a fixed register is a floating-point register for real numbers and vectors, and a general one for everything else.
- `clobber("memory")` says that the code reads or writes memory that no operand names. The flags always count as changed.
- `{0:w}` picks another name of the same register with the letters that LLVM has for the processor. On ARM the name that fits the type is the default, as `w0` for `int32` and `x0` for `int64`.
- x86 code uses Intel syntax. Several lines are easiest to write between `"""`.
- The registers for the stack and the frame cannot be used, and on ARM neither can `x18`. Two operands cannot name the same register, unless one brings a value in and the other takes one out.
- Unknown instructions are reported when the object file is made.
- Assembly cannot run at compile time.

### 18.3 Without an operating system

The targets `x86_64-none` and `aarch64-none` have no operating system. Only what needs no import is available, there is no default allocator, and the program supplies its own entry point and trap handler:

```crucio
@trapHandler never onTrap(TrapInfo info)
{
    while (true) {}
}

extern "C"
{
    uint8 kernelEnd; // From the linker script.
}

@naked @section(".text.boot") @name("_start") pub extern "C" never start()
{
    unsafe asm("hlt");
}
```

- `@trapHandler` gets the message and the place of every failed check. Other targets can have one as well, and then it takes the place of the message and the abort. `release-fast` has no checks and needs none.
- `@section` places a function or global, and the linker keeps it even if nothing uses it. On macOS it is two names, as in `"__TEXT,__boot"`. `@name` sets the linker name of something that is `extern "C"`.
- `@naked` leaves out the code around the body, which can then have only assembly without values.
- `--linker-script` gives the memory layout. The program starts at `_start`, unless the script says otherwise. The same option works for Linux.
- `std.atomics` and `std.vectors` can be imported. The compiler adds what its own code needs, such as copying memory and dividing 128-bit numbers.
- C files and headers can be used too. Only the headers of the compiler exist, such as `stdint.h`.

## 19. Attributes

Attributes stand before what they belong to.

| Attribute | Belongs to | Meaning |
| --- | --- | --- |
| `@escapes` | Parameters, fields, functions | Only pointers that live long enough are allowed there, see [Scoped pointers](#92-scoped-pointers) |
| `@align(n)` | Structs | The address is a multiple of `n`, a power of two |
| `@packed` | Structs | There is no space between the fields |
| `@name("x")` | What is `extern "C"` | Its name for the linker |
| `@section("x")` | Functions, globals | Where it goes in the finished program |
| `@naked` | Functions | There is no code around the body |
| `@trapHandler` | One function | It is called when a check fails |
| `@stepLimit(n)` | Functions | How much the function may calculate while compiling, see [Compile time](#11-compile-time) |
