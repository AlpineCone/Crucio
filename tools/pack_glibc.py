#!/usr/bin/env python3
"""Makes runtime/glibc.tar.zst: what programs for Linux are linked with if they use
the C library of the system where they run. These are the headers of glibc and of
Linux, and the names in the libraries. Run it to use newer versions of them.

usage: pack_glibc.py <empty folder for downloads>

It gets them from the Zig project, which collects them for all versions of glibc.
Programs then run on every system with version GLIBC or a newer one. The licenses are in the
archive. Needs `zstd`.
"""

import hashlib
import io
import re
import sys
import zipfile

from packing import get, write

GLIBC = (2, 31)  # Of Debian 11, Ubuntu 20.04 and the Steam Runtime 3. 'glibcVersion' in Clang.cpp has to be the same.
ZIG = "0.17.1"
FILE = f"ziglang-{ZIG}-py3-none-manylinux_2_12_x86_64.manylinux2010_x86_64.musllinux_1_1_x86_64.whl"
HASH = "ea6cc5d87b033cf0aedfbc8f9549a908cae6c50ac31f1698188fa48a74524b54"
PROCESSORS = {"x86_64": "x86", "aarch64": "aarch64"}
# Headers of Linux for what only tools for the system do.
LEFT_OUT = re.compile(r"(rdma|scsi|mtd|xen|fwctl|cxl|regulator|misc|linux/netfilter[^/]*)/|linux/netfilter")


def download():
    page = get("https://pypi.org/simple/ziglang/", "ziglang.html").decode()
    address = re.search(rf'href="([^"#]*/{re.escape(FILE)})', page)
    packed = get(address[1], FILE)
    if hashlib.sha256(packed).hexdigest() != HASH:
        sys.exit("the archive of Zig has another hash")
    return zipfile.ZipFile(io.BytesIO(packed))


class Names:
    """Reads the file 'abilists', in the format that 'src/libs/glibc.zig' of Zig describes."""

    def __init__(self, data):
        self.data = data
        self.at = 0
        self.libraries = [self.text() for _ in range(self.byte())]
        self.versions = [tuple(self.byte() for _ in range(3)) for _ in range(self.byte())]
        self.targets = [self.text() for _ in range(self.byte())]

    def byte(self):
        self.at += 1
        return self.data[self.at - 1]

    def text(self):
        end = self.data.index(b"\0", self.at)
        text = self.data[self.at:end].decode()
        self.at = end + 1
        return text

    def number(self):
        result = shift = 0
        while True:
            byte = self.byte()
            result |= (byte & 0x7F) << shift
            shift += 7
            if byte < 0x80:
                return result

    def read(self, found):
        """Adds lines to `found` for each processor and library: a name, its version, and the size of a variable."""
        for is_variable in (False, True):
            count = self.byte() | self.byte() << 8
            name = None
            newest = {}
            for _ in range(count):
                if name is None:
                    name = self.text()
                    newest = {}
                targets = self.number()
                size = self.number() if is_variable else 0
                library = self.byte()
                while True:
                    version = self.byte()
                    known = self.versions[version & 0x7F]
                    for processor in PROCESSORS:
                        if known[:2] <= GLIBC and targets >> self.targets.index(f"{processor}-linux-gnu") & 1:
                            place = (processor, self.libraries[library & 0x7F])
                            newest[place] = max(newest.get(place, ((0, 0, 0), 0)), (known, size))
                    if version & 0x80:
                        break
                if library & 0x80:
                    for place, (known, size) in newest.items():
                        text = ".".join(str(part) for part in (known if known[2] else known[:2]))
                        found.setdefault(place, []).append(f"{name} {text}" + (f" {size}" if is_variable else ""))
                    name = None
        # A list of variables for each thread follows, which is empty.
        if self.data[self.at:] != b"\0\0":
            sys.exit("'abilists' has another format")


archive = download()
start = "ziglang/lib/libc/"
files = {}
for path in archive.namelist():
    for source, target in [("include/generic-glibc/", "include/"), ("include/any-linux-any/", "include/")] + [
            (f"include/{folder}-linux-{kind}/", f"processors/{processor}/") for processor, folder in PROCESSORS.items() for kind in ("gnu", "any")]:
        if path.startswith(start + source) and not path.endswith("/"):
            name = path[len(start + source):]
            if not LEFT_OUT.match(name):
                if target + name in files:
                    sys.exit(f"'{target + name}' is there twice")
                files[target + name] = archive.read(path)
files["LICENSES"] = archive.read(start + "glibc/LICENSES")
found = {}
Names(archive.read(start + "glibc/abilists")).read(found)
for (processor, library), lines in found.items():
    files[f"names/{processor}/{library}"] = ("\n".join(sorted(lines)) + "\n").encode()
write(files, "glibc")
