#!/usr/bin/env python3
"""Makes runtime/android.tar.zst: what programs for Android are linked with. These are the
headers of its C library and of the other libraries that every phone has, and the names in
them. Run it to use newer versions of them.

usage: pack_android.py <empty folder for downloads>

It gets them from the Android NDK. Programs then run on every phone with version LEVEL of the
system or a newer one. The licenses are in the archive. Needs `zstd` and `llvm-readelf`.
"""

import hashlib
import io
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

from packing import get, write

LEVEL = 29  # Android 10, the first one with variables for each thread. The same as in 'fullTriple' of the compiler.
FILE = "android-ndk-r29-linux.zip"
HASH = "4abbbcdc842f3d4879206e9695d52709603e52dd68d3c1fff04b3b5e7a308ecf"
PROCESSORS = {"x86_64": "x86_64-linux-android", "aarch64": "aarch64-linux-android"}
LIBRARIES = ["c", "m", "dl", "log", "android", "EGL", "GLESv2", "GLESv3", "OpenSLES", "aaudio", "camera2ndk", "jnigraphics", "mediandk",
             "nativewindow", "vulkan", "z"]
# C++, other processors, and what only tools for the system do.
LEFT_OUT = re.compile(r"(c\+\+|arm-linux-androideabi|i686-linux-android|riscv64-linux-android|rdma|scsi|mtd|xen|misc|sound|drm|video|unicode|"
                      r"OMXAL|linux/netfilter[^/]*)/|linux/netfilter")

readelf = shutil.which("llvm-readelf") or shutil.which("readelf") or sys.exit("this needs 'llvm-readelf'")


def names(library):
    """Lines with a name each, and the size if it is a variable."""
    with tempfile.NamedTemporaryFile() as file:
        file.write(library)
        file.flush()
        table = subprocess.run([readelf, "-W", "--dyn-syms", file.name], capture_output=True, text=True, check=True).stdout
    lines = set()
    for number, _, size, kind, binding, _, section, name in re.findall(r"^\s*(\d+): (\S+)\s+(\d+) (\S+)\s+(\S+)\s+(\S+)\s+(\S+) (\S+)", table, re.M):
        if section not in ("UND", "ABS") and kind in ("FUNC", "OBJECT", "IFUNC", "NOTYPE"):
            name = name.split("@")[0]
            lines.add(f"{name} {size}" if kind == "OBJECT" else name)
    return ("\n".join(sorted(lines)) + "\n").encode()


packed = get(f"https://dl.google.com/android/repository/{FILE}", FILE)
if hashlib.sha256(packed).hexdigest() != HASH:
    sys.exit("the archive of the NDK has another hash")
archive = zipfile.ZipFile(io.BytesIO(packed))
top = "android-ndk-r29/"
start = top + "toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/"
files = {"LICENSE": archive.read(top + "toolchains/llvm/prebuilt/linux-x86_64/sysroot/NOTICE")}
for path in archive.namelist():
    if path.startswith(start + "include/") and not path.endswith("/"):
        name = path[len(start + "include/"):]
        if LEFT_OUT.match(name):
            continue
        for processor, folder in PROCESSORS.items():
            if name.startswith(folder + "/"):
                files[f"processors/{processor}/{name[len(folder) + 1:]}"] = archive.read(path)
                break
        else:
            files["include/" + name] = archive.read(path)
for processor, folder in PROCESSORS.items():
    for library in LIBRARIES:
        files[f"names/{processor}/{library}"] = names(archive.read(f"{start}lib/{folder}/{LEVEL}/lib{library}.so"))
write(files, "android")
