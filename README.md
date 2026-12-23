# Crucio

A small, modern systems language between C and C++, with its compiler, language server and tools in one executable.

- [Language reference](docs/reference.md)
- [Formal grammar](docs/grammar.lark)

## Status

The compiler builds and runs programs. What works so far:

- Modules with `import` and `pub`
- Generic functions and types, and interfaces, both in generic code and through pointers such as `*Writer`
- Code that runs while compiling: `comptime` values, `comptime if` and `comptime for`, `typeInfo`, and any function in a constant
- Pointers and slices that cannot outlive the variable they point to, with `@escapes` for those that are kept
- Resources such as files, which must be released exactly once on every path
- Inline functions, which can use the variables around them without allocating
- Text with values, such as `"{name} is {age}"`, written exactly and without allocating, and the first modules of the standard library: `std.console`, `std.textBuffers` and `std.operatingSystem`
- `test` blocks and `crucio test`
- `crucio language-server` for editors: errors while writing, suggestions, documentation, definitions, uses and renaming, also across C headers
- `--find-races` to find data races, on Linux
- `crucio format` for the usual style, and `crucio doc` for web pages from the comments, with samples that `crucio test` runs
- Projects with several outputs and targets, and packages from folders and Git repositories. `crucio create hello` makes a project
- Threads, locks and atomics in `std.threads` and `std.atomics`
- `std.files`, `std.time` and `std.processes` on Linux, macOS and Windows, and `std.json`
- `std.mathematics` and `std.texts`, loops over iterators, and generic code for numbers
- Lists, maps and sets in `std.collections`, and allocators in `std.memory`. Debug builds find memory that is released twice, never released, or written to after its end
- `import c` for C headers, read by the built-in Clang, and C and C++ files in the same program: `crucio run table.cpp main.cru`
- Functions, globals, structs and enums with methods, and calls to and from C
- All numbers, characters, `bool`, strings, pointers, arrays, slices and optionals
- `if`, `switch`, `while`, `for`, labels, `defer`, `errdefer` and `unsafe`
- Errors with `try`, `catch` and `fail`
- The `debug`, `release-safe` and `release-fast` modes, with checks for overflow, bounds, division, shifts and casts
- `float128` on Linux only, because other systems lack the functions it needs
- Executables, static and shared libraries and object files for Linux, macOS and Windows on x86-64 and ARM64, from any of them. Libraries come with a C header
- Programs for Linux and Windows, also with C files, without anything of the system: `crucio build --target aarch64-linux`
- Projects with a `project.cru`, several outputs and packages from git
- Vectors, unions, functions that build types, inline assembly and volatile access
- Structs, unions and vectors by value between C and Crucio, also in callbacks, and the bit-fields of C
- Programs without an operating system, with `--linker-script`
- Debug information with types and variables, for GDB, LLDB and Visual Studio

From C headers, `long double` on x86-64, atomic types and function pointers with `...` cannot be used yet.

## Building

You need CMake 3.25, a compiler with C++23, and the LLVM package for your system from [CompilerBackend](https://github.com/AlpineJoyrider/CompilerBackend/releases), unpacked.

```
cmake -S . -B build -DCMAKE_PREFIX_PATH=<folder of the package>
cmake --build build
build/crucio run tests/programs/basics.cru
```

Without the package the result can only check syntax. Linking uses the C library of the system if its files are there: on Linux those of the packages `libc6-dev` and `gcc`, on macOS the Xcode command line tools, and on Windows the C++ build tools of Visual Studio. Otherwise the compiler uses its own, which are musl for Linux and mingw-w64 for Windows. Their licenses are in the archives in `runtime/`.

On Windows, give the first command the folder with forward slashes, build with `cmake --build build --config Release`, and find the compiler at `build/Release/crucio.exe`.

## IDE

The folder `ide` has an editor for Crucio that is written in Crucio, with SDL for its window. Everything in it can be done with the mouse. Pop-ups explain names, with the sizes of types and links to other types, and the settings change colors and fonts. It shows mistakes while you type, offers fixes for them, and builds, runs and tests projects.

```
cd ide
python get_sdl.py    # builds SDL. The file says what that needs on Linux
crucio run --mode release-safe
```

It looks for `crucio` next to itself first, and then where the system looks for programs. The variable `CRUCIO` can name another one.

## Other editors

Any editor with support for the Language Server Protocol can use Crucio. It has to run `crucio language-server` for files that end with `.cru`. In Neovim, for example:

```lua
vim.filetype.add({ extension = { cru = "crucio" } })
vim.lsp.config.crucio = { cmd = { "crucio", "language-server" }, filetypes = { "crucio" }, root_markers = { "project.cru" } }
vim.lsp.enable("crucio")
```

## Testing

```
ctest --test-dir build                       # the parser
python tests/run.py build/crucio             # programs, traps and error messages
python tests/projects.py build/crucio        # projects and packages from Git
python tests/formats.py build/crucio         # crucio format
python tests/documentation.py build/crucio   # crucio doc
python tests/ide.py build/crucio             # the IDE, without a screen
python tests/languageServer.py build/crucio  # crucio language-server, also with broken code
python tests/arithmetic.py build/crucio      # integer arithmetic against exact results
python tests/formatting.py build/crucio      # numbers as text against exact results
python tests/jsonTexts.py build/crucio      # JSON against that of Python
python tests/containers.py build/crucio     # lists, maps and sets against those of Python
python tests/mathematics.py build/crucio    # std.mathematics and std.texts against Python
python tests/interop.py build/crucio         # random structs between C and Crucio
python tests/scopes.py build/crucio          # that no pointer outlives its variable, in random programs
python tests/moves.py build/crucio           # that no resource is lost or used twice, in random programs
python tests/fuzz.py build/crucio 60         # damaged programs, for 60 seconds
```

Two more need `pip install lark==1.3.1`:

```
python tools/check_grammar.py                         # the grammar against the reference
python tools/compare_parsers.py build/parserTests     # the parser against the grammar
```
