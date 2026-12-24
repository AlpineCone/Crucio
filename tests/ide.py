"""Builds the IDE, runs its tests, and lets it draw two projects, one with a mistake, without a screen.

usage: python tests/ide.py <crucio> [file for the picture]

Crucio compiles SDL for it, which takes about half a minute the first time.
"""

import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile

IDE = pathlib.Path(__file__).resolve().parent.parent / "ide"
MISTAKE = (0xF0, 0x6A, 0x6A)  # 'bad' in ide/source/theme.cru.


def colors(path):
    """How many pixels have each color."""
    data = path.read_bytes()
    start, _, width, height, _, bits = struct.unpack_from("<IIiiHH", data, 10)
    size = bits // 8
    row = (width * size + 3) // 4 * 4
    counts = {}
    for y in range(abs(height)):
        for x in range(width):
            blue, green, red = data[start + y * row + x * size : start + y * row + x * size + 3]
            counts[red, green, blue] = counts.get((red, green, blue), 0) + 1
    return width, abs(height), counts


def main():
    compiler = pathlib.Path(sys.argv[1]).resolve()
    ending = ".exe" if os.name == "nt" else ""
    subprocess.run([compiler, "test"], cwd=IDE, check=True)
    subprocess.run([compiler, "build", "--mode", "release-safe"], cwd=IDE, check=True)
    program = IDE / "build" / "release-safe" / f"crucio-ide{ending}"

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temporary:
        folder = pathlib.Path(temporary)
        subprocess.run([compiler, "create", folder / "hello"], check=True, stdout=subprocess.DEVNULL)
        (folder / "hello/source/main.cru").write_text('import std.console;\n\nvoid main() {\n    int32 count = "two";\n    console.printLine("{count}");\n}\n')
        subprocess.run([compiler, "create", "--kind", "static-library", folder / "numbers"], check=True, stdout=subprocess.DEVNULL)
        picture = folder / "window.bmp"
        environment = dict(os.environ, SDL_VIDEODRIVER="dummy", CRUCIO=str(compiler))
        subprocess.run([program, "--picture", picture, folder / "numbers", folder / "hello"], env=environment, check=True, timeout=60)
        width, height, counts = colors(picture)
        if len(sys.argv) > 2:
            pathlib.Path(sys.argv[2]).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(picture, sys.argv[2])
    if width < 1000 or height < 600 or len(counts) < 100:
        sys.exit(f"the picture is wrong: {width} x {height} with {len(counts)} colors")
    if counts.get(MISTAKE, 0) < 40:
        sys.exit("the mistake in the project is not shown")
    print(f"the IDE works: a picture with {width} x {height} pixels and {len(counts)} colors")


main()
