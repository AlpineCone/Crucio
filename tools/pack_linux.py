#!/usr/bin/env python3
"""Makes runtime/linux.tar.zst: the C library and the small functions of the
compiler library that `crucio` compiles for Linux programs which need nothing
from the system. Run it to use newer versions of them.

usage: pack_linux.py <empty folder for downloads>

It gets musl (MIT license) and parts of compiler-rt (Apache 2.0 with the LLVM
exception), leaves out what other processors need, and makes the headers that
the makefile of musl makes. The licenses are in the archive. Needs `zstd`.
"""

import hashlib
import io
import pathlib
import re
import subprocess
import sys
import tarfile
import urllib.request

MUSL = "1.2.6"
MUSL_HASH = "d585fd3b613c66151fc3249e8ed44f77020cb5e6c1e635a616d3f9f82460512a"
MUSL_URL = f"http://archive.ubuntu.com/ubuntu/pool/universe/m/musl/musl_{MUSL}.orig.tar.gz"
LLVM = "23.1.8"
LLVM_URL = f"https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-{LLVM}/compiler-rt/"
PROCESSORS = ("x86_64", "aarch64")

downloads = pathlib.Path(sys.argv[1])
files = {}


def get(url, name):
    path = downloads / name
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(url) as answer:
            path.write_bytes(answer.read())
    return path.read_bytes()


def all_types(text):
    """What tools/mkalltypes.sed of musl does."""
    def guarded(name, line):
        return f"#if defined(__NEED_{name}) && !defined(__DEFINED_{name})\n{line}\n#define __DEFINED_{name}\n#endif\n"
    out = []
    for line in text.splitlines():
        if match := re.fullmatch(r"TYPEDEF (.*) ([^ ]*);", line):
            line = guarded(match[2], f"typedef {match[1]} {match[2]};")
        elif match := re.fullmatch(r"(STRUCT|UNION) +([^ ]*) (.*);", line):
            kind = match[1].lower()
            line = guarded(f"{kind}_{match[2]}", f"{kind} {match[2]} {match[3]};")
        out.append(line)
    return "\n".join(out) + "\n"


packed = get(MUSL_URL, "musl.tar.gz")
if hashlib.sha256(packed).hexdigest() != MUSL_HASH:
    sys.exit("the archive of musl has another hash")
musl = {}
with tarfile.open(fileobj=io.BytesIO(packed)) as archive:
    for member in archive:
        if member.isfile():
            musl[member.name.split("/", 1)[1]] = archive.extractfile(member).read()

for name, content in musl.items():
    parts = name.split("/")
    others = {path.split("/")[1] for path in musl if path.startswith("arch/")} - {"generic", *PROCESSORS}
    if parts[0] not in ("src", "include", "arch", "crt", "ldso", "COPYRIGHT") or others.intersection(parts) or name.endswith(".in"):
        continue
    # The older allocator, and the dynamic linker except for how a program starts.
    if name.startswith("src/malloc/oldmalloc/") or (parts[0] == "ldso" and name != "ldso/dlstart.c"):
        continue
    if "crti" in name or "crtn" in name:
        continue
    # `import c` must find the headers of one processor in one folder.
    if parts[0] == "arch" and parts[2] == "bits":
        for processor in PROCESSORS if parts[1] == "generic" else (parts[1],):
            if parts[1] != "generic" or f"arch/{processor}/bits/{parts[3]}" not in musl:
                files[f"musl/bits/{processor}/bits/{parts[3]}"] = content
        continue
    files["musl/" + name] = content
for processor in PROCESSORS:
    text = musl[f"arch/{processor}/bits/alltypes.h.in"].decode() + musl["include/alltypes.h.in"].decode()
    files[f"musl/bits/{processor}/bits/alltypes.h"] = all_types(text).encode()
    calls = musl[f"arch/{processor}/bits/syscall.h.in"].decode()
    calls += "".join(line.replace("__NR_", "SYS_", 1) + "\n" for line in calls.splitlines() if "__NR_" in line)
    files[f"musl/bits/{processor}/bits/syscall.h"] = calls.encode()
files["musl/src/internal/version.h"] = f'#define VERSION "{MUSL}"\n'.encode()

# The functions for numbers that processors cannot handle by themselves.
lists = get(LLVM_URL + "lib/builtins/CMakeLists.txt", "builtins/CMakeLists.txt").decode()
sources = []
for group in ("GENERIC_SOURCES", "GENERIC_TF_SOURCES", "x86_80_BIT_SOURCES"):
    sources += re.search(rf"set\({group}\n(.*?)\)", lists, re.S)[1].split()
skipped = ("apple_versioning.c", "os_version_check.c", "trampoline_setup.c")
waiting = [name for name in sources if name not in skipped]
while waiting:
    name = waiting.pop()
    if f"builtins/{name}" in files:
        continue
    content = get(LLVM_URL + "lib/builtins/" + name, "builtins/" + name)
    files[f"builtins/{name}"] = content
    waiting += re.findall(r'^\s*#\s*include "([^"/]+)"', content.decode(), re.M)
files["builtins/LICENSE.TXT"] = get(LLVM_URL + "LICENSE.TXT", "builtins/LICENSE.TXT")

out = io.BytesIO()
with tarfile.open(fileobj=out, mode="w", format=tarfile.GNU_FORMAT) as archive:
    for name in sorted(files):
        if len(name) >= 100:
            sys.exit(f"'{name}' is too long for the reader in the compiler")
        member = tarfile.TarInfo(name)
        member.size = len(files[name])
        archive.addfile(member, io.BytesIO(files[name]))
target = pathlib.Path(__file__).resolve().parent.parent / "runtime" / "linux.tar.zst"
target.write_bytes(subprocess.run(["zstd", "-19", "-c"], input=out.getvalue(), stdout=subprocess.PIPE, check=True).stdout)
print(f"{len(files)} files, {len(out.getvalue())} bytes, packed {target.stat().st_size}")
