# Crucio

**A small, modern systems language between C and C++.** As direct as C, with the safety and comfort that you expect today, and without a runtime or a garbage collector.

[![Test](https://github.com/AlpineJoyrider/Crucio/actions/workflows/test.yml/badge.svg?branch=main)](https://github.com/AlpineJoyrider/Crucio/actions/workflows/test.yml?query=branch%3Amain)

[Guide](docs/guide.md) · [Language reference](docs/reference.md) · [Using SDL3](docs/sdl3.md) · [Grammar](docs/grammar.lark)

```crucio
import std.collections;
import std.console;
import std.texts;

enum Size { Short, Long }

Size sizeOfWord(string word)
{
    return if (word.length > 4) .Long else .Short;
}

void main()
{
    var counts = collections.Map<string, int32>.create();
    defer counts.release();     // Without this line, the program does not compile.
    for (word in texts.splitWords("green fish and blue fish and seahorses"))
    {
        *counts.getOrAdd(word, 0) += 1;
    }

    for (i, word in counts.keys())
    {
        val count = counts.values()[i];
        switch (sizeOfWord(word))
        {
            .Short => console.printLine("{word:<10} {count}"),
            .Long => console.printLine("{word:<10} {count}  (a long word)"),
        }
    }
}
```

```text
green      1  (a long word)
fish       2
and        2
blue       1
seahorses  1  (a long word)
```

## Why Crucio

- **Safe by default.** Pointers cannot outlive what they point to, `null` has to be checked, resources have to be released, and errors cannot be overlooked. The compiler finds all of this. Indexes and arithmetic are checked while the program runs. What cannot be checked stands after the word `unsafe`.
- **Nothing hidden.** There are no exceptions, no hidden allocations, no implicit copies of resources and no overloading. What a line costs is visible in the line.
- **Modern where it counts.** Generics with interfaces, enums with data, `switch` that knows all cases, optionals, inline functions, values inside of texts, vectors, and ordinary functions that run while compiling.
- **C without bindings.** `import c "SDL3/SDL.h" as sdl;` is all it takes. C, C++ and Objective-C files can be part of a project, and Crucio libraries come with a C header.
- **Everything in one file.** The compiler, linker, formatter, test runner, documentation generator, package manager and language server are one executable that needs nothing else.
- **Builds for everywhere from anywhere.** Linux, Windows and macOS, on x86-64 and ARM64, as programs that are one file, libraries for apps on Android, and also machines without an operating system.
- **An IDE of its own**, written in Crucio.

## Getting started

1. **Get the compiler.** Open the [latest successful run](https://github.com/AlpineJoyrider/Crucio/actions/workflows/test.yml?query=branch%3Amain+is%3Asuccess), and download the package for your system under *Artifacts*. You have to be signed in to GitHub. It contains the compiler `crucio` and the IDE `crucio-ide`. Unpack it, and add the folder to your `PATH`. You can also [build it yourself](#building-the-compiler).
2. **Make a project and start it.**

   ```
   crucio create hello
   cd hello
   crucio run
   ```

3. **Learn the language** with the [guide](docs/guide.md). If you know C or C++, its [last chapter](docs/guide.md#29-coming-from-c-and-c) shows what is called differently.

The commands that you need most:

| Command | |
| --- | --- |
| `crucio create --kind static-library shapes` | Makes a library in a new folder |
| `crucio run` | Builds the project and starts it |
| `crucio build --mode release-safe` | Builds a fast program with all checks. `release-fast` leaves the checks out |
| `crucio build --target x86_64-windows` | Builds for another system |
| `crucio test` | Runs the tests, and the samples in the documentation |
| `crucio format` | Puts all files into the usual style |
| `crucio doc` | Makes web pages from the comments |
| `crucio help` | Shows everything else |

## The IDE

![The IDE, with a pop-up that explains a function of SDL](docs/images/ide.png)

Start `crucio-ide`, or press **Run** in it. Everything works with the mouse, and nothing has to be configured:

- Mistakes show up while you type, often with a fix that takes one click.
- Suggestions fit the place, and the search forgives typing errors.
- Pop-ups explain every name, also those from C headers, with links to the types in them, their size and their alignment.
- It builds, runs and tests projects, goes to declarations and uses, and renames things everywhere.
- The debugger stops a program with one click next to a line, steps through it, and shows and changes its variables.
- Files and folders can be made, renamed and moved to the trash everywhere.
- The bodies of functions, types and blocks can be hidden with the arrow next to the line number.
- Long lines have a scroll bar at the bottom, in the code and in the output. Shift with the wheel moves sideways as well.
- Several projects can be open at once, such as a library and a program that uses it. Mistakes, searching, renaming and the debugger work across all of them.
- Every project opens as it was left: with the same files, cursors and breakpoints.
- Colors, fonts and sizes can be changed in the settings.

It is written in Crucio, and builds with nothing but the compiler. The first time takes about half a minute longer, because Crucio compiles SDL as well:

```
cd ide
crucio run --mode release-safe
```

It looks for `crucio` next to itself first, and then where the system looks for programs. The variable `CRUCIO` can name another one.

### Other editors

Any editor with support for the Language Server Protocol can use Crucio. It has to run `crucio language-server` for files that end with `.cru`. In Neovim, for example:

```lua
vim.filetype.add({ extension = { cru = "crucio" } })
vim.lsp.config.crucio = { cmd = { "crucio", "language-server" }, filetypes = { "crucio" }, root_markers = { "project.cru" } }
vim.lsp.enable("crucio")
```

`crucio debug-adapter` is the debugger, for editors with support for the Debug Adapter Protocol. With [nvim-dap](https://github.com/mfussenegger/nvim-dap), that is:

```lua
local dap = require("dap")
dap.adapters.crucio = { type = "executable", command = "crucio", args = { "debug-adapter" } }
dap.configurations.crucio = { { type = "crucio", request = "launch", name = "Debug", program = "${workspaceFolder}" } }
```

## Documentation

| | |
| --- | --- |
| [Guide](docs/guide.md) | Teaches the whole language with samples, one topic at a time |
| [Language reference](docs/reference.md) | All rules and the standard library, for looking things up |
| [Using SDL3](docs/sdl3.md) | From an empty folder to a window, with SDL inside of the program |
| [Grammar](docs/grammar.lark) | The formal grammar |

`crucio doc --library` makes web pages of the standard library.

## Building the compiler

The compiler is written in C++23. You need CMake 3.25, a recent GCC, Clang or Visual Studio, and the LLVM package for your system from [CompilerBackend](https://github.com/AlpineJoyrider/CompilerBackend/releases), unpacked.

```
cmake -S . -B build -DCMAKE_PREFIX_PATH=<folder of the package>
cmake --build build
build/crucio run tests/programs/basics.cru
```

Without the package the result can only check syntax. Linking uses the C library of the system if its files are there: on Linux those of the packages `libc6-dev` and `gcc`, on macOS the Xcode command line tools, and on Windows the C++ build tools of Visual Studio. Otherwise the compiler uses its own, which are musl or the names in glibc for Linux, and mingw-w64 for Windows. Their licenses are in the archives in `runtime/`.

On Windows, give the first command the folder with forward slashes, build with `cmake --build build --config Release`, and find the compiler at `build/Release/crucio.exe`.

## Layout of the repository

| Folder | |
| --- | --- |
| `source` | The compiler: `syntax`, `semantic`, `c` for C headers, `backend`, `server` for editors, and more |
| `library` | The standard library, in Crucio |
| `runtime` | The C libraries that the compiler brings for Linux and Windows |
| `ide` | The IDE, in Crucio |
| `examples` | Projects to start from |
| `docs` | The guide, the reference and the tutorial |
| `tests`, `tools` | See below |

## Testing

```
ctest --test-dir build                       # the parser
python tests/run.py build/crucio             # programs, traps and error messages
python tests/projects.py build/crucio        # projects and packages from Git
python tests/formats.py build/crucio         # crucio format
python tests/documentation.py build/crucio   # crucio doc
python tests/guide.py build/crucio           # every sample in the guide and in this file
python tests/ide.py build/crucio             # the IDE, without a screen
python tests/languageServer.py build/crucio  # crucio language-server, also with broken code
python tests/debugger.py build/crucio        # crucio debug-adapter: steps, variables, crashes and threads
python tests/arithmetic.py build/crucio      # integer arithmetic against exact results
python tests/formatting.py build/crucio      # numbers as text against exact results
python tests/jsonTexts.py build/crucio       # JSON against that of Python
python tests/containers.py build/crucio      # lists, maps and sets against those of Python
python tests/mathematics.py build/crucio     # std.mathematics and std.texts against Python
python tests/interop.py build/crucio         # random structs between C and Crucio
python tests/scopes.py build/crucio          # that no pointer outlives its variable, in random programs
python tests/moves.py build/crucio           # that no resource is lost or used twice, in random programs
python tests/fuzz.py build/crucio 60         # damaged programs, for 60 seconds
```

The programs in `tools` are written in Crucio. Two of them are tests as well:

```
build/crucio test --project tools                                       # what the tools have in common
build/crucio run --project tools check-grammar                          # the grammar against the reference
build/crucio run --project tools compare-parsers build/parserTests      # the parser against the grammar
```

The others get newer versions of what the compiler and the packages bring along. Each says what it needs when it starts without arguments, except for `update-sdl`, which starts right away. They are much faster with `--mode release-safe`:

```
build/crucio run --project tools --mode release-safe pack-linux <empty folder>   # runtime/linux.tar.zst
```

| Tool | Makes |
| --- | --- |
| `pack-linux` | `runtime/linux.tar.zst`, from musl and compiler-rt |
| `pack-glibc` | `runtime/glibc.tar.zst`, from what the Zig project collects |
| `pack-windows` | `runtime/windows.tar.zst`, from mingw-w64 |
| `pack-macos` | `runtime/macos.tar.zst`, from the Zig project |
| `pack-android` | `runtime/android.tar.zst`, from the Android NDK |
| `update-sdl` | `packages/sdl`, from the source of SDL |

## Known gaps

- C headers: `long double` on x86-64, atomic types, and function pointers with `...` cannot be used. C++ headers cannot be imported, but C++ files can be part of a project.
- `float128` works on Linux only, because other systems lack the functions that it needs.
- `--find-races` works on Linux only.
- Programs for macOS that use its frameworks have to be built on a Mac.

## License

Crucio is under the [Apache License 2.0 with LLVM Exceptions](LICENSE), the license of LLVM and Clang. You may use, change and share it, also in commercial products. Programs that you build with Crucio are yours: the parts of the standard library in them do not ask for a notice. A program for Linux or Windows that was built without the libraries of the system also contains parts of musl or mingw-w64, whose licenses want their notice to come along.

What other people made keeps its own license:

| Part | License |
| --- | --- |
| LLVM, Clang and LLD, inside of the compiler | Apache 2.0 with LLVM Exceptions |
| zlib, zstd and libxml2, inside of the compiler | zlib, BSD and MIT |
| musl and mingw-w64, for programs that use nothing of the system | MIT, and the licenses in the archives in `runtime` |
| [The headers and names of Android](tools/source/packAndroid.cru), for libraries in apps | BSD, Apache 2.0 and others, all in the archive in `runtime` |
| The headers of glibc and Linux, for programs that use the glibc of a system | LGPL 2.1 and GPL 2 with the exception for system calls, which leave your programs free |
| [SDL](packages/sdl/SDL/LICENSE.txt), in the IDE and in `packages/sdl` | zlib |
| [Headers for Linux](packages/sdl/linux/licenses) that SDL is compiled with | MIT and similar, and LGPL 2.1 |
| The fonts Inter and JetBrains Mono, in the IDE | SIL Open Font License |

The downloads have the texts of all these licenses in the folder `licenses`.
