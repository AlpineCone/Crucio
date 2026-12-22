# Crucio

A small, modern systems language between C and C++, with its compiler, language server and tools in one executable.

- [Language reference](docs/reference.md)
- [Formal grammar](docs/grammar.lark)

## Status

The compiler reads Crucio code and reports syntax errors. It does not check types or produce programs yet.

## Building

You need CMake 3.25 and a compiler with C++23.

```
cmake -S . -B build
cmake --build build
ctest --test-dir build
build/crucio check file.cru
```

Two more checks need Python and `pip install lark==1.3.1`:

```
python tools/check_grammar.py                         # the grammar against the reference
python tools/compare_parsers.py build/parserTests     # the parser against the grammar
```
