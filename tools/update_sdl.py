"""Puts another version of SDL into 'packages/sdl'. Only those who work on Crucio need this.

usage: python tools/update_sdl.py

Change VERSION and HASH first. It runs on Debian or Ubuntu, and needs CMake, GCC and these packages:
    sudo apt-get install cmake gcc libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev \\
        libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev libegl-dev \\
        libgl-dev libdbus-1-dev libudev-dev libasound2-dev libpulse-dev libpipewire-0.3-dev

SDL finds out with CMake what a Linux system has. Everyone gets the result of that, 'settings/linux.h', and the
headers it needs, so that nobody else needs CMake or these packages. SDL loads the libraries themselves when a
program starts, and does without those that are missing.
"""

import concurrent.futures
import hashlib
import json
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

VERSION = "3.4.22"
ADDRESS = f"https://static.crates.io/crates/sdl3-src/sdl3-src-{VERSION}.crate"  # The source of SDL, unchanged.
HASH = "2cbd7913d7516da9b6b06701ef3b0b6f0aaba998d3ab8845c87cddd649ba30bd"

PACKAGE = pathlib.Path(__file__).resolve().parent.parent / "packages" / "sdl"

# Folders in 'src' for systems that the package does not support, and what is not part of the library.
LEFT_OUT = {
    "3ds", "bsd", "dist", "documentation", "doxygen", "freebsd", "gdk", "haiku", "hidtest", "m4", "n3ds", "netbsd", "ngage",
    "openbsd", "openvr", "pp_data_dump", "ps2", "psp", "qnx", "raspberry", "riscos", "subprojects", "test", "testgui", "udev", "vita",
    "vitagxm", "vivante",
}

# These belong to the C library and the compiler, which a Linux system always has together.
FROM_SYSTEM = ("libc6-dev", "linux-libc-dev", "libgcc-", "libcrypt-dev")

SETTINGS_START = """// What SDL can use on Linux. 'tools/update_sdl.py' wrote this with the help of CMake.
#ifndef sdlSettingsForLinux
#define sdlSettingsForLinux

"""

# Not every Linux has these functions in its C library, and SDL has its own.
OWN_FUNCTIONS = {"HAVE_STRLCPY", "HAVE_STRLCAT", "HAVE_WCSLCPY", "HAVE_WCSLCAT"}


def run(*command, **options):
    return subprocess.run([str(part) for part in command], check=True, stdout=subprocess.PIPE, text=True, **options).stdout


def windows_files(source):
    """The files in SDL's project for Visual Studio, without those in C++."""
    text = (source / "VisualC" / "SDL" / "SDL.vcxproj").read_text()
    names = [name.replace("\\", "/") for name in re.findall(r'<ClCompile Include="([^"]+\.c)"', text)]
    return [name.removeprefix("../../") for name in names if not name.endswith("/pch.c")]


def mac_files(source):
    """The files in SDL's project for Xcode, without those for iPhones."""
    text = (source / "Xcode" / "SDL" / "SDL.xcodeproj" / "project.pbxproj").read_text()
    paths = {key: path.strip('"') for key, path in re.findall(r"(\w{24}) /\*[^*]*\*/ = \{isa = PBXFileReference;[^}]*?path = ([^;]+);", text)}
    parents = {}
    folders = {}
    for key, body in re.findall(r"(\w{24})(?: /\*[^*]*\*/)? = \{\s*isa = PBXGroup;(.*?)\n\t\t\};", text, re.S):
        path = re.search(r"\bpath = ([^;]+);", body)
        folders[key] = path.group(1).strip('"') if path else ""
        for child in re.findall(r"(\w{24})", re.search(r"children = \((.*?)\);", body, re.S).group(1)):
            parents[child] = key

    def full(key):
        path = pathlib.PurePosixPath(paths[key])
        while key in parents:
            key = parents[key]
            path = pathlib.PurePosixPath(folders[key]) / path
        return os.path.normpath(pathlib.PurePosixPath("Xcode/SDL") / path)

    files = []
    for key in re.findall(r"in Sources \*/ = \{isa = PBXBuildFile; fileRef = (\w{24})", text):
        if key in paths and paths[key].endswith((".c", ".m")):
            files.append(full(key))
    phones = {"ios", "uikit", "coremotion"}
    return [name for name in files if not phones & set(name.split("/"))]


def linux_files(source, folder):
    """What CMake finds: the files, the settings, the generated files for Wayland, and the headers of the system."""
    build = folder / "build"
    left_out = [f"-DSDL_{name}=OFF" for name in ("SHARED", "TESTS", "TEST_LIBRARY", "EXAMPLES", "INSTALL_DOCS", "KMSDRM", "IBUS")]
    run("cmake", "-S", source, "-B", build, "-DCMAKE_BUILD_TYPE=Release", "-DSDL_STATIC=ON", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", *left_out)
    rules = (build / "CMakeFiles" / "SDL3-static.dir" / "build.make").read_text()
    for name in sorted(set(re.findall(r"wayland-generated-protocols/[\w-]+\.[ch](?=:)", rules))):
        run("make", "-s", "-C", build, "-f", "CMakeFiles/SDL3-static.dir/build.make", name)
    commands = [one for one in json.loads((build / "compile_commands.json").read_text()) if "cmake_pch" not in one["file"]]

    def headers(command):
        flags = shlex.split(command["command"])
        flags = [flag for flag in flags[1:flags.index("-o")] if "cmake_pch" not in flag and flag not in ("-include", "-Winvalid-pch")]
        text = run("gcc", "-M", *flags, command["file"], cwd=command["directory"])
        return {os.path.normpath(name) for name in text.replace("\\\n", " ").split()[1:] if name.startswith("/usr/")}

    with concurrent.futures.ThreadPoolExecutor() as pool:
        used = sorted(set().union(*pool.map(headers, commands)))
    return build, [one["file"] for one in commands], used


def write_settings(build):
    lines = []
    for line in (build / "include-config-release" / "build_config" / "SDL_build_config.h").read_text().splitlines():
        define = re.match(r"#define (\w+)", line)
        if define is None or define.group(1) in OWN_FUNCTIONS | {"SDL_build_config_h_"} or not re.match(r"#define \w+(\(.*\))? \S", line):
            continue
        if re.fullmatch(r"SDL_DISABLE_(NEON|LSX|LASX|SSE\w*|MMX|AVX\w*)", define.group(1)):
            continue  # SDL sees by itself what the processor has.
        lines.append(line.rstrip())
    # The names that input methods use are in 'linux/include/ibus.h', so its large headers are not needed.
    lines += ["#define HAVE_IBUS_IBUS_H 1", "#define SDL_USE_IME 1"]
    (PACKAGE / "settings" / "linux.h").write_text(SETTINGS_START + "\n".join(dict.fromkeys(lines)) + "\n\n#endif\n")


def copy_headers(used):
    """Copies headers of the system, together with their licenses."""
    target = PACKAGE / "linux" / "include"
    licenses = PACKAGE / "linux" / "licenses"
    for old in target.iterdir():
        if old.is_dir():
            shutil.rmtree(old)
        elif old.name != "ibus.h":
            old.unlink()
    shutil.rmtree(licenses, ignore_errors=True)
    licenses.mkdir()
    for line in run("dpkg", "-S", *used).splitlines():
        owner, path = line.split(": ", 1)
        owner = owner.split(":")[0]
        if owner.startswith(FROM_SYSTEM):
            continue
        # Some are in a folder with a version, which programs are told about, or in one for the processor.
        name = re.sub(r"^/usr/(include/(dbus-1\.0|libdecor-0|pipewire-0\.3|spa-0\.2)/|include/|lib/[^/]+/dbus-1\.0/include/)", "", path)
        if (PACKAGE / "linux" / "wayland" / name).exists():
            continue  # SDL's own is newer.
        (target / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target / name)
        shutil.copyfile(f"/usr/share/doc/{owner}/copyright", licenses / f"{owner}.txt")


def copy_source(source):
    target = PACKAGE / "SDL"
    shutil.rmtree(target, ignore_errors=True)
    endings = (".c", ".h", ".m", ".cpp", ".hpp", ".inc")

    def skipped(folder, names):
        path = pathlib.Path(folder)
        return [name for name in names if (path / name).is_dir() and name in LEFT_OUT
                or (path / name).is_file() and (not name.endswith(endings) or name.startswith("vulkan") and name.endswith(".hpp"))]

    shutil.copytree(source / "src", target / "src", ignore=skipped)
    shutil.copytree(source / "include", target / "include", ignore=skipped)
    shutil.copyfile(source / "LICENSE.txt", target / "LICENSE.txt")


def write_project(lists):
    text = (PACKAGE / "project.cru").read_text()
    for system, files in lists.items():
        lines = "".join(f'    "{name}",\n' for name in sorted(files))
        text, count = re.subn(rf"(\[\]string {system}Files = \[\n).*?(\];)", lambda match: match.group(1) + lines + match.group(2), text, flags=re.S)
        if count != 1:
            sys.exit(f"'project.cru' has no place for the files of {system}")
    text = re.sub(r'version = "[^"]+"', f'version = "{VERSION}"', text)
    (PACKAGE / "project.cru").write_text(text)


def main():
    if len(sys.argv) > 1:
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory() as temporary:
        folder = pathlib.Path(temporary)
        archive = folder / "sdl.tar.gz"
        with urllib.request.urlopen(ADDRESS) as answer:
            archive.write_bytes(answer.read())
        if hashlib.sha256(archive.read_bytes()).hexdigest() != HASH:
            sys.exit("the downloaded archive is not the one that was expected")
        with tarfile.open(archive) as files:
            files.extractall(folder, filter="data")
        source = folder / f"sdl3-src-{VERSION}" / "SDL"

        build, linux, used = linux_files(source, folder)
        generated = build / "wayland-generated-protocols"
        shutil.rmtree(PACKAGE / "linux" / "wayland", ignore_errors=True)
        shutil.copytree(generated, PACKAGE / "linux" / "wayland")
        write_settings(build)
        copy_headers(used)
        copy_source(source)

        def here(name):
            path = pathlib.Path(name)
            return f"linux/wayland/{path.name}" if path.is_relative_to(generated) else f"SDL/{path.relative_to(source)}"

        lists = {
            "windows": [f"SDL/{name}" for name in windows_files(source)] + ["extra/gameInput.c"],
            "mac": [f"SDL/{name}" for name in mac_files(source)],
            "linux": [here(name) for name in linux] + ["SDL/src/core/linux/SDL_ibus.c"],  # See write_settings.
        }
        # SDL's projects also have files for other systems, which are empty everywhere else.
        write_project({system: [name for name in files if not LEFT_OUT & set(name.split("/"))] for system, files in lists.items()})
        print(f"SDL {VERSION} is in {PACKAGE}")


main()
