#!/usr/bin/env python3
"""Relink the headless smoke target against a reusable ARM64 runtime archive."""
import argparse
from pathlib import Path
import shlex
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    args = parser.parse_args()
    build = args.build.resolve(strict=True)
    objects = Path("CMakeFiles/gow_rt.dir")
    command = shlex.split((build / objects / "link.txt").read_text(encoding="utf-8"))
    runtime_prefix = (objects / "runtime").as_posix() + "/"
    fixture_prefix = (objects / "build/gen/BIFROST").as_posix() + "/"
    runtime = [word for word in command if word.startswith(runtime_prefix) and word.endswith(".o")]
    fixture = [word for word in command if word.startswith(fixture_prefix) and word.endswith(".o")]
    if not runtime or not fixture or command.count("-o") != 1:
        raise SystemExit("unexpected headless CMake link inputs")

    archive = "libbifrost_runtime.a"
    temporary = Path(build / (archive + ".new"))
    output = "gow_rt_BIFROST_archive"
    try:
        subprocess.run(["ar", "rcs", temporary.name, *runtime], cwd=build, check=True)
        temporary.replace(build / archive)
    finally:
        temporary.unlink(missing_ok=True)

    # Keep CMake's own compiler flags and dependency order. Move the test
    # objects ahead of the archive so their references pull in runtime members.
    start = min(command.index(word) for word in runtime + fixture)
    relink = command[:start] + fixture + [archive] + [
        word for word in command[start:] if word not in runtime and word not in fixture
    ]
    relink[relink.index("-o") + 1] = output
    subprocess.run(relink, cwd=build, check=True)
    print(f"runtime_objects={len(runtime)} synthetic_objects={len(fixture)}")
    print(f"runtime_archive_bytes={(build / archive).stat().st_size}")


if __name__ == "__main__":
    main()
