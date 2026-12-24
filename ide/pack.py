"""Puts the IDE and the compiler into one archive that people can start from.

usage: python pack.py <crucio> <archive without ending>

The IDE has to be built with '--mode release-safe' already. The result is a zip file for
Windows, and a tar.gz file for Linux and macOS, where the IDE is an application.
"""

import os
import pathlib
import plistlib
import shutil
import subprocess
import sys
import tempfile

IDE = pathlib.Path(__file__).resolve().parent
README = """Start '{program}'. The compiler '{compiler}' next to it is all that it needs.
{more}
The compiler works without the IDE too: '{compiler} help' shows how.

The folder 'packages' has SDL3 for your own projects. Copy it into a project, and name it in 'project.cru':

    dependencies = [Dependency {{ name = "sdl", path = "packages/sdl" }}],
"""


def main():
    compiler, archive = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]).resolve()
    archive.parent.mkdir(parents=True, exist_ok=True)
    ending = ".exe" if os.name == "nt" else ""
    program = IDE / "build" / "release-safe" / f"crucio-ide{ending}"
    with tempfile.TemporaryDirectory() as temporary:
        folder = pathlib.Path(temporary) / "Crucio"
        licenses = folder / "licenses"
        licenses.mkdir(parents=True)
        for path in (IDE / "source" / "assets").glob("*-license.txt"):
            shutil.copy(path, licenses)
        # For projects that use SDL, see docs/sdl3.md.
        sdl = IDE.parent / "packages" / "sdl"
        shutil.copytree(sdl, folder / "packages" / "sdl", ignore=shutil.ignore_patterns("build"))
        shutil.copy(sdl / "SDL" / "LICENSE.txt", licenses / "SDL-license.txt")
        shutil.copy(IDE.parent / "LICENSE", folder / "LICENSE.txt")
        # Those of the C libraries that the compiler brings for other systems.
        for system in ("linux", "glibc", "android", "windows"):
            unpacked = pathlib.Path(temporary) / system
            unpacked.mkdir()
            subprocess.run(["cmake", "-E", "tar", "xf", IDE.parent / "runtime" / f"{system}.tar.zst"], cwd=unpacked, check=True)
            for path in [*unpacked.rglob("COPYING*"), *unpacked.rglob("COPYRIGHT*"), *unpacked.rglob("LICENSE*")]:
                if path.is_file():
                    name = "-".join(path.relative_to(unpacked).parts)
                    shutil.copy(path, licenses / f"{system}-{name}")
        # Those of the libraries in the compiler, if the build of CMake said where they are.
        for path in pathlib.Path(os.environ.get("CMAKE_PREFIX_PATH", "nowhere")).glob("LICENSES/*"):
            shutil.copy(path, licenses)
        if sys.platform == "darwin":
            contents = folder / "Crucio.app" / "Contents"
            (contents / "MacOS").mkdir(parents=True)
            (contents / "Resources").mkdir()
            shutil.copy(program, contents / "MacOS")
            # This is where a program in an application looks for what belongs to it.
            shutil.copy(compiler, contents / "Resources" / "crucio")
            information = {
                "CFBundleName": "Crucio",
                "CFBundleExecutable": "crucio-ide",
                "CFBundleIdentifier": "org.crucio.ide",
                "CFBundlePackageType": "APPL",
                "CFBundleShortVersionString": "0.1.0",
                "CFBundleVersion": "1",
                "LSMinimumSystemVersion": "12.0",
                "NSHighResolutionCapable": True,
            }
            (contents / "Info.plist").write_bytes(plistlib.dumps(information))
            subprocess.run(["codesign", "--force", "--sign", "-", contents / "Resources" / "crucio"], check=True)
            subprocess.run(["codesign", "--force", "--sign", "-", folder / "Crucio.app"], check=True)
            more = (
                "\nmacOS stops programs from the internet that Apple has not checked. If it does, run this once in\n"
                "a terminal in this folder:\n\n    xattr -dr com.apple.quarantine Crucio.app\n"
            )
            names = {"program": "Crucio.app", "compiler": "Crucio.app/Contents/Resources/crucio", "more": more}
        else:
            shutil.copy(program, folder)
            shutil.copy(compiler, folder)
            names = {"program": program.name, "compiler": compiler.name, "more": ""}
        (folder / "README.txt").write_text(README.format(**names))
        made = shutil.make_archive(str(archive), "zip" if os.name == "nt" else "gztar", folder.parent, "Crucio")
    print(f"made {made}")


main()
