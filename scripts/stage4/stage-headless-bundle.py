#!/usr/bin/env python3
"""Stage the runtime libraries and translator for an isolated ARM64 smoke test."""
import argparse
from pathlib import Path
import re
import shlex
import shutil


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("build", type=Path)
    parser.add_argument("bundle", type=Path)
    args = parser.parse_args()
    source, build = (p.resolve(strict=True) for p in (args.source, args.build))
    link = shlex.split((build / "CMakeFiles/gow_rt.dir/link.txt").read_text())
    dependencies = link[link.index("-o") + 2:]
    libs = ["lib/libbifrost_runtime.a"]
    archives = [build / "libbifrost_runtime.a"]
    for entry in dependencies:
        if entry in {"-lm", "-lpthread"}:
            libs.append(entry)
            continue
        archive = (build / entry).resolve(strict=True)
        if (not archive.is_relative_to(build) or not re.fullmatch(r"lib[\w.-]+\.a", archive.name)
                or f"lib/{archive.name}" in libs):
            raise SystemExit(f"unexpected native link input: {entry}")
        archives.append(archive)
        libs.append(f"lib/{archive.name}")

    bundle = args.bundle
    bundle.mkdir()
    for name in ("lib", "include", "recomp"):
        (bundle / name).mkdir()
    for archive in archives:
        shutil.copyfile(archive, bundle / "lib" / archive.name)
    shutil.copyfile(source / "LICENSE", bundle / "UPSTREAM-LICENSE")
    shutil.copyfile(source / "runtime/psp_rt.h", bundle / "include/psp_rt.h")
    for name in ("recomp.py", "allegrex.py", "emitc.py", "pspelf.py", "runtime_funcs.json"):
        shutil.copyfile(source / "recomp" / name, bundle / "recomp" / name)
    (bundle / "link-inputs.txt").write_text("\n".join(libs) + "\n", encoding="ascii")
    print(f"static_archives={len(archives)}")
    print(f"runtime_and_translator_bytes={sum(p.stat().st_size for p in bundle.rglob('*') if p.is_file())}")


if __name__ == "__main__":
    main()
