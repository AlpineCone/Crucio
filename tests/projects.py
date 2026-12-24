#!/usr/bin/env python3
"""Tests projects and packages: builds them in new folders with real Git
repositories next to them.

usage: projects.py <crucio>
"""

import os
import pathlib
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

compiler = str(pathlib.Path(sys.argv[1]).resolve())
EXE = ".exe" if os.name == "nt" else ""
problems = []
checks = 0


def crucio(folder, *arguments):
    result = subprocess.run([compiler, *arguments], cwd=folder, capture_output=True, text=True, timeout=100)
    return result.returncode, result.stdout + result.stderr


def expect(name, result, code, *texts):
    global checks
    checks += 1
    if result[0] != code or not all(text in result[1] for text in texts):
        problems.append(f"{name}: exit code {result[0]} instead of {code}, wanted {texts}\n{result[1]}")


def write(folder, files):
    for name, text in files.items():
        path = folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, newline="\n")


def git(folder, *arguments):
    subprocess.run(["git", "-c", "user.name=test", "-c", "user.email=test@localhost", "-c", "core.autocrlf=false", *arguments],
                   cwd=folder, check=True, capture_output=True)


def package(root, name, tag, files):
    """Puts a version of a package into its repository."""
    folder = root / name
    if not folder.exists():
        folder.mkdir()
        git(folder, "init", "-q")
    write(folder, files)
    git(folder, "add", "-A")
    git(folder, "commit", "-q", "-m", tag)
    git(folder, "tag", tag)
    return folder.as_posix()


def new_project(root):
    expect("create", crucio(root, "create", "hello"), 0, "made 'hello'")
    expect("create twice", crucio(root, "create", "hello"), 1, "exists already")
    expect("a bad name", crucio(root, "create", "hel lo"), 2, "letters")
    expect("create a library", crucio(root, "create", "--kind", "static-library", "numbers"), 0, "crucio build")
    expect("build a new library", crucio(root / "numbers", "build"), 0, "numbers")
    expect("test a new library", crucio(root / "numbers", "test"), 0, "1 test, 0 failed")
    expect("a library with a bad name", crucio(root, "create", "--kind", "static-library", "num-bers"), 2, "like a variable")
    expect("an unknown kind", crucio(root, "create", "--kind", "module", "other"), 2, "static-library")
    hello = root / "hello"
    expect("run", crucio(hello, "run"), 0, "Hello, world")
    expect("run below", crucio(hello / "source", "run"), 0, "Hello, world")
    expect("run from outside", crucio(root, "run", "--project", "hello"), 0, "Hello, world")
    expect("build", crucio(hello, "build", "--mode", "release-safe"), 0, "built build/release-safe/hello" + EXE)
    expect("no project", crucio(root, "build"), 1, "project.cru")
    expect("check", crucio(hello, "check"), 0)


def outputs(root):
    folder = root / "outputs"
    write(folder, {
        "project.cru": """string shared = "common.c";
Project project = Project {
    name = "several",
    outputs = [
        Output { name = "first", source = "source/first.cru", files = ["c/only.c"] },
        Output { name = "second" },
        Output { name = "shapes", kind = .StaticLibrary },
        Output { name = "loaded", kind = .SharedLibrary, source = "source/shapes.cru" },
        Output { name = "single", kind = .Object, source = "source/shapes.cru" },
    ],
    files = if (target.operatingSystem == .Windows) ["c/common.c"] else ["c/common.c"],
    includeFolders = ["c/include"],
    definitions = ["LIMIT=8"],
};
""",
        "source/first.cru": """import std.console;
import parts.helper;
extern "C" int32 only();
void main() { console.printLine("first {helper.twice(4)} {unsafe only()}"); }
test "in first" { expect(helper.twice(1) == 2); }
""",
        "source/main.cru": """import std.console;
import std.processes;
import parts.helper;
void main() {
    console.printLine("second {helper.fromHeader()}");
    val arguments = processes.programArguments();
    defer arguments.release();
    for (argument in arguments.items()) { console.printLine("<{argument}>"); }
}
""",
        "source/parts/helper.cru": """import c "common.h" as common;
pub int32 twice(int32 value) { return value * 2; }
pub int32 fromHeader() { return common.commonNumber(); }
test "helper works" { expect(twice(2) == 4); }
""",
        "source/shapes.cru": 'pub extern "C" int32 area(int32 side) { return side * side; }\n',
        "c/only.c": "int only(void) { return 3; }\n",
        "c/common.c": '#include "common.h"\nint commonNumber(void) { return LIMIT; }\n',
        "c/include/common.h": "int commonNumber(void);\n",
    })
    expect("all outputs", crucio(folder, "build"), 0, "debug/first", "debug/second", "shapes", "loaded", "single")
    built = {path.name for path in (folder / "build" / "debug").iterdir()}
    for name in ("first" + EXE, "second" + EXE, "shapes.h", "loaded.h"):
        if name not in built:
            problems.append(f"{name} was not built: {built}")
    expect("one output", crucio(folder, "build", "first"), 0, "built build/debug/first")
    expect("no such output", crucio(folder, "build", "third"), 1, "no output 'third'")
    expect("which program", crucio(folder, "run"), 1, "several programs")
    expect("run first", crucio(folder, "run", "first"), 0, "first 8 3")
    expect("run second", crucio(folder, "run", "second", "a", "-b"), 0, "second 8", "<a>", "<-b>")
    expect("tests", crucio(folder, "test"), 0, "2 tests, 0 failed")
    expect("some tests", crucio(folder, "test", "in first"), 0, "1 test, 0 failed")
    expect("options for files", crucio(folder, "build", "-o", "x"), 2, "project.cru")
    expect("another target", crucio(folder, "build", "single", "--target", "aarch64-linux"), 0, "build/aarch64-linux/debug/single.o")


def windows_and_frameworks(root):
    folder = root / "windowed"
    write(folder, {
        "project.cru": """Project project = Project {
    name = "windowed",
    outputs = [Output { name = "quiet", hasConsole = false }, Output { name = "loud" }],
    frameworks = ["CoreFoundation"],
    files = ["version.c"],
};
""",
        # On macOS the check needs a function that is not in the C library.
        "version.c": """int hasFeature(void) {
#ifdef __APPLE__
    if (__builtin_available(macOS 12.0, *)) { return 1; }
    return 0;
#else
    return 1;
#endif
}
""",
        "source/main.cru": 'extern "C" { int32 hasFeature(); }\nint32 main() { return unsafe hasFeature() - 1; }\n',
    })
    for architecture in ("x86_64", "aarch64"):
        expect("windows", crucio(folder, "build", "--target", f"{architecture}-windows", "--self-contained"), 0)
        for name, wanted in (("quiet", 2), ("loud", 3)):
            data = (folder / f"build/{architecture}-windows/debug/{name}.exe").read_bytes()
            header = int.from_bytes(data[0x3C:0x40], "little")
            subsystem = int.from_bytes(data[header + 0x5C : header + 0x5E], "little")
            expect(f"the console of {name}", (subsystem, ""), wanted)
    # Only macOS has frameworks, so this must work everywhere.
    expect("run", crucio(folder, "run", "quiet"), 0)
    if sys.platform == "darwin":
        wrong = crucio(folder, "build", "--framework", "NoSuchFramework")
        expect("a framework that is not there", wrong, 1, "NoSuchFramework")


def kept_objects(root):
    """The results of C files stay until something that went into them changes."""
    folder = root / "kept"
    write(folder, {
        "project.cru": """Project project = Project {
    name = "kept",
    files = ["value.c", "broken.c", "objective.m", "assembly.s"],
    includeFolders = ["headers", "more"],
};
""",
        "value.c": '#include "outer.h"\n#warning remember this\nint value(void) { return VALUE; }\n',
        "broken.c": "int other(void) { return 1; }\n",
        # Apple's systems count references automatically.
        "objective.m": """#if !defined(__OBJC__) || (defined(__APPLE__) && !__has_feature(objc_arc))
#error "this is no Objective-C"
#endif
int objective(void) { return 5; }
""",
        "assembly.s": "// Nothing.\n",
        "headers/outer.h": '#include "inner.h"\n',
        "headers/inner.h": "#define VALUE 10\n",
        "source/main.cru": """import std.console;
extern "C" { int32 value(); int32 other(); int32 objective(); }
void main() { console.printLine("got {unsafe (value() + other() + objective())}"); }
""",
    })
    expect("C files", crucio(folder, "run"), 0, "got 16", "remember this")
    # Warnings are still there when nothing is compiled.
    expect("kept C files", crucio(folder, "run"), 0, "got 16", "remember this")
    write(folder, {"headers/inner.h": "#define VALUE 20\n"})
    expect("a header changed", crucio(folder, "run"), 0, "got 26")
    write(folder, {"broken.c": "int other(void) { return nothing; }\n"})
    expect("a broken C file", crucio(folder, "run"), 1, "nothing", "broken.c' could not be compiled")
    write(folder, {"broken.c": "int other(void) { return 1; }\n", "headers/inner.h": "#define VALUE 10\n"})
    expect("as it was", crucio(folder, "run"), 0, "got 16")
    (folder / "headers" / "inner.h").unlink()
    expect("a header is gone", crucio(folder, "run"), 1, "inner.h")
    write(folder, {"more/inner.h": "#define VALUE 30\n"})
    expect("a header moved", crucio(folder, "run"), 0, "got 36")
    if sys.platform == "darwin":
        write(folder, {
            "objective.m": """#import <Foundation/Foundation.h>
int objective(void) { return (int)[NSString stringWithFormat:@"%d", 12345].length; }
""",
        })
        expect("Foundation", crucio(folder, "run", "--framework", "Foundation", "-lobjc"), 0, "got 36")


def system_library(root):
    """Programs for Linux that load libraries of the system can be built everywhere."""
    folder = root / "loading"
    write(folder, {
        "project.cru": """Project project = Project {
    name = "loading",
    dependencies = [Dependency { name = "loader", path = "loader" }],
};
""",
        "source/main.cru": 'import loader;\nvoid main() { loader.load(); }\n',
        "loader/project.cru": 'Project project = Project { name = "loader", files = ["load.c"], loadsLibraries = true };\n',
        "loader/source/loader.cru": 'extern "C" void loadAll();\npub void load() { unsafe loadAll(); }\n',
        # What is not in glibc itself, or has another name in old versions.
        "loader/load.c": """#ifdef __linux__
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
static atomic_int number;
static void last(void) { printf("last %d\\n", atomic_fetch_add(&number, 1)); }
static void nothing(void) {}
static void* work(void* value) { errno = 5; atomic_fetch_add(&number, 10); return value; }
__attribute__((constructor)) static void first(int count, char** arguments) { printf("first %d\\n", count); }
void loadAll(void) {
    struct stat state;
    pthread_t thread;
    atexit(last);
    pthread_atfork(nothing, nothing, nothing);
    const int isFolder = stat("/", &state) == 0 && S_ISDIR(state.st_mode) && fstat(1, &state) == 0;
    errno = 0;
    pthread_create(&thread, NULL, work, NULL);
    pthread_join(thread, NULL);
    printf("folder %d, errno %d, loaded %d, exp %.3f\\n", isFolder, errno, dlopen("libm.so.6", RTLD_NOW) != NULL, exp(1.0));
}
#else
void loadAll(void) {}
#endif
""",
        "shared.cru": 'pub extern "C" int32 area(int32 side) { return side * side; }\n',
    })
    for architecture in ("x86_64", "aarch64"):
        expect("glibc", crucio(folder, "build", "--target", f"{architecture}-linux"), 0)
        data = (folder / f"build/{architecture}-linux/debug/loading").read_bytes()
        newest = max(int(version) for version in re.findall(rb"GLIBC_2\.(\d+)", data))
        if b"ld-linux-" not in data or newest > 31:
            problems.append(f"the program for {architecture} does not run with glibc 2.31, but with 2.{newest}")
        shared = ("build", "--kind", "shared-library", "--self-contained", "--target", f"{architecture}-linux", "-o", "libshared.so", "shared.cru")
        expect("a shared library", crucio(folder, *shared), 0)
    if sys.platform == "linux":
        expect("run with glibc", crucio(folder, "run"), 0, "first 1", "folder 1, errno 0, loaded 1, exp 2.718", "last 10")


def android(root):
    """A program for Android is a library with 'main', and needs only libraries of the phone."""
    folder = root / "android"
    write(folder, {
        "project.cru": """Project project = Project
{
    name = "app",
    files = if (target.isAndroid) ["phone.c"] else [],
    libraries = if (target.isAndroid) ["android", "vulkan"] else [],
};
""",
        "source/main.cru": """import std.console;
extern "C" int32 levelOfSystem();
void main()
{
    comptime if (target.isAndroid) { console.printLine("level {unsafe levelOfSystem()}"); }
    console.printLine("{target.operatingSystem == .Linux}");
}
""",
        "phone.c": """#include <android/log.h>
#include <android/native_window.h>
#include <jni.h>
#include <math.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <vulkan/vulkan.h>
#ifndef __ANDROID__
#error "not for Android"
#endif
static _Thread_local int number;
static void last(void) {}
int levelOfSystem(void) {
    struct stat state;
    unsigned version = 0;
    atexit(last);
    vkEnumerateInstanceVersion(&version);
    number += stat("/", &state) + (int)sin(version) + ANativeWindow_getWidth(NULL);
    __android_log_print(ANDROID_LOG_INFO, "test", "%d", number);
    return __ANDROID_API__;
}
""",
    })
    for architecture, machine in (("x86_64", 62), ("aarch64", 183)):
        expect("android", crucio(folder, "build", "--target", f"{architecture}-android"), 0, "libapp.so")
        path = folder / f"build/{architecture}-android/debug/libapp.so"
        if not path.exists():
            continue
        kind, foundMachine, needed, names, alignment = read_library(path.read_bytes())
        if (kind, foundMachine) != (3, machine) or "main" not in names or alignment < 16384:
            problems.append(f"the library for Android on {architecture} is of kind {kind}, for {foundMachine}, with pages of {alignment}")
        others = needed - {"libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so", "libvulkan.so"}
        if others or "libc.so" not in needed:
            problems.append(f"the library for Android on {architecture} needs {needed}")


def read_library(data):
    """The kind, the processor, the needed libraries, the names for others and the size of pages of a 64-bit ELF file."""
    kind, machine = struct.unpack_from("<HH", data, 16)
    start, = struct.unpack_from("<Q", data, 32)
    size, count = struct.unpack_from("<HH", data, 54)
    parts = [struct.unpack_from("<IIQQQQQQ", data, start + i * size) for i in range(count)]
    place = lambda address: next(address - part[3] + part[2] for part in parts if part[0] == 1 and part[3] <= address < part[3] + part[5])
    dynamic = next(part for part in parts if part[0] == 2)
    entries = [struct.unpack_from("<QQ", data, dynamic[2] + i) for i in range(0, dynamic[5], 16)]
    table = dict(entries)
    texts = place(table[5])
    text = lambda offset: data[texts + offset:data.index(0, texts + offset)].decode()
    symbols = [struct.unpack_from("<IBBH", data, i) for i in range(place(table[6]), texts, 24)] if table[6] < table[5] else []
    names = {text(symbol[0]) for symbol in symbols if symbol[3] != 0 and 0 < symbol[0] < table[10]}
    return kind, machine, {text(value) for tag, value in entries if tag == 1}, names, min(part[7] for part in parts if part[0] == 1)


def mistakes(root):
    cases = {
        "no value": ("int32 a = 3;", "a value with the name 'project'"),
        "wrong type": ("int32 project = 3;", "is no 'Project'"),
        "calls": ('string f() { return "a"; } Project project = Project { name = f() };', "has only values"),
        "a call": ('Project project = Project { name = embed("x") };', "cannot call functions"),
        "imports": ('import std.console; Project project = Project { name = "a" };', "has only values"),
        "a bad name": ('Project project = Project { name = "a/b" };', "the name of a project"),
        "outputs": ('Project project = Project { name = "a", outputs = [Output { name = "b" }, Output { name = "b" }] };', "two outputs"),
        "both": ('Project project = Project { name = "a", dependencies = [Dependency { name = "b" }] };', "either 'git' or 'path'"),
        "version": ('Project project = Project { name = "a", dependencies = [Dependency { name = "b", git = "x" }] };', "needs a 'version'"),
        "import name": ('Project project = Project { name = "a", dependencies = [Dependency { name = "b-c", path = "x" }] };', "cannot be imported"),
        "missing": ('Project project = Project { name = "a", dependencies = [Dependency { name = "b", path = "x" }] };', "has no file"),
        "unknown field": ('Project project = Project { name = "a", color = "red" };', "color"),
    }
    folder = root / "mistakes"
    for name, (text, message) in cases.items():
        write(folder, {"project.cru": text, "source/main.cru": "void main() {}"})
        expect(name, crucio(folder, "build"), 1, message)


def packages(root):
    repositories = root / "repositories"
    repositories.mkdir()
    manifest = 'Project project = Project {{ name = "{}", version = "{}", {} }};\n'
    base = lambda version, number: {
        "project.cru": manifest.format("base", version, 'files = ["part.c"]'),
        "source/base.cru": f"extern \"C\" int32 partOfBase();\npub int32 number() {{ return {number} + unsafe partOfBase(); }}\n"
                           "test \"not ours\" { expect(false); }\n",
        "part.c": "#warning not ours\nint partOfBase(void) { return 1000; }\n",
    }
    address = package(repositories, "base", "1.0.0", base("1.0.0", 100))
    package(repositories, "base", "v1.2.0", base("1.2.0", 120))
    package(repositories, "base", "1.3.0", base("1.3.0", 130))
    package(repositories, "base", "2.0.0", base("2.0.0", 200))
    use = lambda name, version: f'Dependency {{ name = "{name}", git = "{address}", version = "{version}" }}'
    middle = package(repositories, "middle", "0.1.0", {
        "project.cru": manifest.format("middle", "0.1.0", f'dependencies = [{use("ground", "1.2.0")}]'),
        "source/tools/first.cru": "import ground;\nimport helper;\npub int32 value() { return ground.number() + helper.one(); }\n",
        "source/helper.cru": "pub int32 one() { return 1; }\n",
    })
    app = root / "app"
    local = 'Dependency { name = "near", path = "../near" }'
    remote = f'Dependency {{ name = "middle", git = "{middle}", version = "0.1.0" }}'
    write(root / "near", {
        "project.cru": 'Project project = Project { name = "base", sourceFolder = "code/" };\n',
        "code/base.cru": "import helper;\npub int32 number() { return helper.two(); }\n",
        "code/helper.cru": 'pub int32 two() { return cast<int32>(embed("data/two.txt").length); }\n',
        "code/data/two.txt": "ab",
    })
    project = lambda *all: {"project.cru": manifest.format("app", "1.0.0", f'dependencies = [{", ".join(all)}]')}
    write(app, {
        **project(use("base", "1.0.0"), local, remote),
        "source/main.cru": """import std.console;
import base;
import near.base as near;
import middle.tools.first;
import helper;
void main() { console.printLine("{base.number()} {near.number()} {first.value()} {helper.name()}"); }
test "ours" { expect(base.number() == 1120); }
""",
        "source/helper.cru": 'pub string name() { return "own"; }\n',
    })
    # Both use 1.2.0, the lowest version that is new enough for both.
    expect("packages", crucio(app, "run"), 0, "1120 2 1121 own", "getting version 1.2.0")
    lock = (app / "project.lock").read_text()
    lines = [line.split() for line in lock.splitlines() if not line.startswith("#")]
    if [line[:2] for line in lines] != sorted([[address, "1.0.0"], [address, "1.2.0"], [middle, "0.1.0"]]):
        problems.append(f"project.lock is wrong:\n{lock}")
    result = crucio(app, "run")
    expect("again", result, 0, "1120 2 1121 own")
    if "getting" in result[1]:
        problems.append("packages are fetched again")
    if "not ours" in result[1]:
        problems.append("warnings about C files of packages are shown")
    expect("tests of packages do not run", crucio(app, "test"), 0, "1 test, 0 failed")

    fetched = next((app / "build" / "packages").glob("base-1.2.0-*"))
    write(fetched, {"source/base.cru": "pub int32 number() { return 0; }\n"})
    expect("changed files", crucio(app, "build"), 1, "were changed")
    shutil.rmtree(fetched)
    expect("fetched again", crucio(app, "run"), 0, "1120 2 1121 own")

    # The tag moves to other code.
    shutil.rmtree(app / "build")
    write(repositories / "base", base("1.2.0", 666))
    git(repositories / "base", "commit", "-q", "-a", "-m", "changed")
    git(repositories / "base", "tag", "-f", "v1.2.0")
    expect("a tag that moved", crucio(app, "run"), 1, "is not what 'project.lock' says")

    write(app, project(use("base", "1.3.0"), local, remote))
    expect("a newer version", crucio(app, "run"), 0, "1130 2 1131 own")
    if "1.0.0" in (app / "project.lock").read_text():
        problems.append("project.lock keeps versions that are not used")
    write(app, project(use("base", "2.0.0"), local, remote))
    expect("different first numbers", crucio(app, "run"), 1, "do not mix")
    write(app, project(use("base", "9.0.0"), local))
    expect("no such version", crucio(app, "run"), 1, "cannot get version 9.0.0")
    write(app, project(use("base", "main"), local))
    expect("no version", crucio(app, "run"), 1, "has to look like")


def remove(function, path, _):
    os.chmod(path, stat.S_IWRITE)
    function(path)


root = pathlib.Path(tempfile.mkdtemp(prefix="crucio-projects-")).resolve()
try:
    for part in (new_project, outputs, windows_and_frameworks, kept_objects, system_library, android, mistakes, packages):
        part(root)
finally:
    shutil.rmtree(root, onerror=remove)
print("\n".join(problems))
print(f"{checks} checks, {len(problems)} problems")
sys.exit(1 if problems else 0)
