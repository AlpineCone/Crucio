"""What the scripts that make the archives in runtime/ have in common."""

import io
import pathlib
import subprocess
import sys
import tarfile
import urllib.request


def get(url, name):
    """Downloads a file into the folder of the first argument, if it is not there."""
    path = pathlib.Path(sys.argv[1]) / name
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(url) as answer:
            path.write_bytes(answer.read())
    return path.read_bytes()


def write(files, name):
    """Packs the files, whose names lead to their bytes, into runtime/<name>.tar.zst."""
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=tarfile.GNU_FORMAT) as archive:
        for path in sorted(files):
            if len(path) >= 100:
                sys.exit(f"'{path}' is too long for the reader in the compiler")
            member = tarfile.TarInfo(path)
            member.size = len(files[path])
            archive.addfile(member, io.BytesIO(files[path]))
    target = pathlib.Path(__file__).resolve().parent.parent / "runtime" / f"{name}.tar.zst"
    packed = subprocess.run(["zstd", "-19", "--long=27", "-c"], input=out.getvalue(), stdout=subprocess.PIPE, check=True).stdout
    target.write_bytes(packed)
    print(f"{len(files)} files, {len(out.getvalue())} bytes, packed {len(packed)}")
