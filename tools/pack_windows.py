#!/usr/bin/env python3
"""Makes runtime/windows.tar.zst: the headers, the start-up code and the names in
the DLLs of Windows, all from mingw-w64, which `crucio` uses for Windows programs
without Visual Studio. Run it to use a newer version.

usage: pack_windows.py <empty folder for downloads>

Most of mingw-w64 is in the public domain, and the rest has licenses that allow
this. They are in the archive. Needs `zstd` and `cc`.
"""

import hashlib
import io
import re
import subprocess
import sys
import tarfile

from packing import get, write

VERSION = "14.0.0"
HASH = "d71cc644cd5a37c337f2719f3e0c79d89e8d8d5fb9e2952a62d3fa23623dc137"
URL = f"https://codeload.github.com/mingw-w64/mingw-w64/tar.gz/refs/tags/v{VERSION}"
PROCESSORS = {"x86_64": "64", "aarch64": "arm64"}

packed = get(URL, "mingw.tar.gz")
if hashlib.sha256(packed).hexdigest() != HASH:
    sys.exit("the archive of mingw-w64 has another hash")
mingw = {}
with tarfile.open(fileobj=io.BytesIO(packed)) as archive:
    for member in archive:
        if member.isfile():
            mingw[member.name.split("/", 1)[1]] = archive.extractfile(member).read()

files = {name: mingw[name] for name in mingw if name.startswith(("COPYING", "DISCLAIMER"))}

# All headers end up in one folder.
for name, content in mingw.items():
    parts = name.split("/")
    if parts[:2] in (["mingw-w64-headers", "crt"], ["mingw-w64-headers", "include"]):
        if re.search(r"\.(h|hxx|inl|c|h16)$", name) and parts[2] != "wrl":
            files["include/" + "/".join(parts[2:])] = content
# As its script for the configuration does it.
text = mingw["mingw-w64-headers/crt/_mingw.h.in"].decode()
text = text.replace("@DEFAULT_MSVCRT_VERSION@", "0xE00").replace("@DEFAULT_WIN32_WINNT@", "0xa00")
files["include/_mingw.h"] = text.encode()

# The lists of source files in the makefile.
CRT = "mingw-w64-crt/"
lists = {}
for name, value in re.findall(r"^(src_\w+) *\+?= *((?:.*\\\n)*.*)$", re.sub(r"^if ARM64EC$.*?^endif$", "", mingw[CRT + "Makefile.am"].decode(), flags=re.S | re.M), re.M):
    lists.setdefault(name, []).extend(value.replace("\\\n", " ").split())


def sources(name):
    for word in lists[name]:
        if match := re.fullmatch(r"\$\((\w+)\)", word):
            yield from sources(match[1])
        elif word.endswith((".c", ".S")):
            yield word


# Most of these have only the numbers of interfaces, so they are compiled when a
# program asks for them.
OTHERS = ("uuid", "ws2_32", "dxguid", "dinput8", "ksuser", "dmoguids", "strmiids", "wmcodecdspuuid", "mfuuid", "sapi", "sensorsapi",
          "locationapi", "portabledeviceguids", "taskschd", "wbemuuid", "shell32", "gdiplus", "windowscodecs", "amstrmid", "msxml6")
for processor, ending in PROCESSORS.items():
    # Those of the C library itself are compiled in another way.
    own = set(sources("src_ucrtbase" + ending))
    lines = []
    for group in ("libmingw32", "libmingwex", "libmingwex" + ending, "intrincs", "intrincs" + ending, "ucrtbase" + ending):
        lines += [f"{'ucrt' if name in own else 'c'} {name}" for name in sources("src_" + group)]
    for group in OTHERS:
        lines += [f"{group} {name}" for name in sources("src_lib" + group)]
    files[f"sources/{processor}"] = "\n".join(dict.fromkeys(lines)).encode() + b"\n"

# With the headers that they need.
waiting = [line.split()[1] for processor in PROCESSORS for line in files[f"sources/{processor}"].decode().splitlines()]
waiting += ["crt/crtexe.c", "crt/crtdll.c"]
while waiting:
    name = waiting.pop()
    if "crt/" + name in files:
        continue
    files["crt/" + name] = mingw[CRT + name]
    folder = name.rpartition("/")[0]
    for wanted in re.findall(r'^\s*#\s*include\s*["<]([^">]+)[">]', mingw[CRT + name].decode("latin-1"), re.M):
        for place in (folder + "/", "include/"):
            path = place + wanted
            while match := re.search(r"[^/]+/\.\./", path):
                path = path.replace(match[0], "", 1)
            if CRT + path in mingw:
                waiting.append(path)
                break

# The names in each DLL, where the preprocessor chooses those for a processor.
for processor, ending in PROCESSORS.items():
    found = {}
    for folder in (f"lib{ending}", "lib-common"):
        for name in sorted(mingw):
            if name.startswith(f"{CRT}{folder}/") and name.endswith((".def", ".def.in")):
                found.setdefault(name.split("/")[-1].removesuffix(".in").removesuffix(".def"), name)
    for library, name in found.items():
        if library.startswith(("msvcr", "msvcp", "api-ms-win-core", "ext-ms")) or "_windowsapp" in library:
            continue
        text = mingw[name].decode("latin-1")
        if name.endswith(".in"):
            def include(match):
                return mingw[CRT + "def-include/" + match[1]].decode("latin-1") if CRT + "def-include/" + match[1] in mingw else \
                    mingw[CRT + "lib-common/" + match[1]].decode("latin-1")
            while re.search(r'^#include "', text, re.M):
                text = re.sub(r'^#include "(.*)"$', include, text, flags=re.M)
            text = subprocess.run(["cc", "-E", "-P", "-undef", "-w", "-x", "assembler-with-cpp", f"-D__{processor}__", "-"], input=text,
                                  stdout=subprocess.PIPE, text=True, check=True).stdout
        # `name@8` is only for 32 bits.
        lines = [re.sub(r"^(\w+)@\d+", r"\1", line.split(";")[0].rstrip()) for line in text.splitlines()]
        files[f"names/{processor}/{library}.def"] = "\n".join(line for line in lines if line).encode() + b"\n"

write(files, "windows")
