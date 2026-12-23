"""Builds SDL as a static library with only what the IDE uses, and puts it into 'external'.

usage: python get_sdl.py [options for CMake]

It needs CMake and a C compiler. On Linux it also needs the headers of X11 and Wayland:
    sudo apt-get install libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev \\
        libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libegl-dev libgl-dev \\
        libdbus-1-dev libibus-1.0-dev
"""

import hashlib
import pathlib
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

VERSION = "3.4.22"
ADDRESS = f"https://static.crates.io/crates/sdl3-src/sdl3-src-{VERSION}.crate"  # The source of SDL, unchanged.
HASH = "2cbd7913d7516da9b6b06701ef3b0b6f0aaba998d3ab8845c87cddd649ba30bd"

LEFT_OUT = ["SHARED", "TESTS", "TEST_LIBRARY", "EXAMPLES", "AUDIO", "CAMERA", "JOYSTICK", "HAPTIC", "HIDAPI", "SENSOR", "INSTALL_DOCS"]


def main():
    external = pathlib.Path(__file__).resolve().parent / "external"
    options = sys.argv[1:]
    isWindows = platform.system() == "Windows" or any("SYSTEM_NAME=Windows" in option for option in options)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temporary:
        folder = pathlib.Path(temporary)
        archive = folder / "sdl.tar.gz"
        with urllib.request.urlopen(ADDRESS) as answer:
            archive.write_bytes(answer.read())
        if hashlib.sha256(archive.read_bytes()).hexdigest() != HASH:
            sys.exit("the downloaded archive is not the one that was expected")
        with tarfile.open(archive) as files:
            files.extractall(folder, filter="data")

        source = folder / f"sdl3-src-{VERSION}" / "SDL"
        build = folder / "build"
        command = ["cmake", "-S", source, "-B", build, "-DCMAKE_BUILD_TYPE=Release", "-DSDL_STATIC=ON"]
        command += [f"-DSDL_{name}=OFF" for name in LEFT_OUT]
        command += ["-DCMAKE_POLICY_DEFAULT_CMP0091=NEW", "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded"]
        subprocess.run(command + options, check=True)
        subprocess.run(["cmake", "--build", build, "--config", "Release", "--parallel"], check=True)
        installed = folder / "installed"
        subprocess.run(["cmake", "--install", build, "--config", "Release", "--prefix", installed], check=True)

        external.mkdir(exist_ok=True)
        shutil.copytree(installed / "include", external / "include", dirs_exist_ok=True)
        library = next(path for path in (installed / "lib").iterdir() if path.suffix in (".a", ".lib") and "SDL3" in path.name)
        shutil.copyfile(library, external / ("SDL3.lib" if isWindows else "libSDL3.a"))
        shutil.copyfile(source / "LICENSE.txt", external / "SDL-license.txt")
    print(f"SDL {VERSION} is in {external}")


main()
