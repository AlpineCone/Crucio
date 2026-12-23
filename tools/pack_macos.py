#!/usr/bin/env python3
"""Makes runtime/macos.tar.zst: the names of the functions and variables in the
system library of macOS, which is all that a linker needs to know about it. It
gets them from the Zig project. Run it to use a newer list.

usage: pack_macos.py <empty folder for downloads>

Nothing of Apple is in the archive except these names. Needs `zstd`.
"""

import re

from packing import get, write

ZIG = "0.15.2"
URL = f"https://raw.githubusercontent.com/ziglang/zig/{ZIG}/lib/libc/darwin/libSystem.tbd"
# The parts of the library that programs may use.
PARTS = ("compiler_rt", "copyfile", "commonCrypto", "dispatch", "dyld", "keymgr", "macho", "removefile", "system_asl", "system_blocks",
         "system_c", "system_info", "system_kernel", "system_m", "system_malloc", "system_notify", "system_platform", "system_pthread",
         "system_trace", "unwind", "xpc")

found = {"x86_64": set(), "aarch64": set()}
for document in get(URL, "libSystem.tbd").decode().split("\n--- "):
    name = re.search(r"install-name: +'/usr/lib/system/lib(\w+)\.dylib'", document)
    if name is None or name[1] not in PARTS:
        continue
    for targets, rest in re.findall(r"- targets: +\[(.*?)\](.*?)(?=\n  - targets|\Z)", document, re.S):
        for symbols in re.findall(r"symbols: +\[(.*?)\]", rest, re.S):
            names = {symbol.strip().strip("'") for symbol in symbols.split(",")}
            for processor, target in (("x86_64", "x86_64-macos"), ("aarch64", "arm64-macos")):
                if target in [each.strip() for each in targets.split(",")]:
                    found[processor] |= names
write({f"names/{processor}": ("\n".join(sorted(names)) + "\n").encode() for processor, names in found.items()}, "macos")
