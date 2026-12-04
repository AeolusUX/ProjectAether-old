#!/usr/bin/env python3
"""Write a synthetic PSP ELF and one runtime test case. No disc is needed."""
import json
from pathlib import Path
import struct
import sys

BASE = 0x08804000
EXPECTED_V0 = 42


def create_fixture(directory):
    directory.mkdir(parents=True, exist_ok=True)
    # addiu v0,a0,7; nop; jr ra; addiu v0,v0,1 (return delay slot).
    text = struct.pack("<4I", 0x24820007, 0, 0x03E00008, 0x24420001)
    module = struct.pack("<HH28s5I", 0, 1, b"BifrostSmoke", 0, 0, 0, 0, 0)
    names = b"\0.text\0.rodata.sceModuleInfo\0.shstrtab\0"
    headers = (
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
        (names.index(b".text"), 1, 6, 0, 0x100, len(text), 0, 0, 4, 0),
        (names.index(b".rodata"), 1, 2, 0x20, 0x120, len(module), 0, 0, 4, 0),
        (names.index(b".shstrtab"), 3, 0, 0, 0x180, len(names), 0, 0, 1, 0),
    )
    elf = bytearray(0x200 + 40 * len(headers))
    ident = b"\x7fELF\x01\x01\x01" + bytes(9)
    struct.pack_into("<16sHHIIIIIHHHHHH", elf, 0, ident, 2, 8, 1, 0, 52, 0x200,
                     0, 52, 32, 1, 40, len(headers), 3)
    struct.pack_into("<8I", elf, 52, 1, 0x100, 0, 0, 0x20 + len(module),
                     0x20 + len(module), 5, 0x100)
    elf[0x100:0x100 + len(text)] = text
    elf[0x120:0x120 + len(module)] = module
    elf[0x180:0x180 + len(names)] = names
    for index, header in enumerate(headers):
        struct.pack_into("<10I", elf, 0x200 + 40 * index, *header)
    (directory / "BIFROST.elf").write_bytes(elf)
    (directory / "functions.json").write_text(json.dumps({
        "image_base": hex(BASE),
        "text": [hex(BASE), hex(BASE + len(text) - 1)],
        "functions": [{"addr": hex(BASE), "name": "smoke_add",
                       "ranges": [[hex(BASE), hex(BASE + len(text) - 4)]]}],
        "jumptables": [],
    }), encoding="utf-8")
    (directory / "nids.tsv").write_text("", encoding="utf-8")
    registers = [0] * 69
    registers[0] = BASE
    registers[1 + 4] = 34   # a0
    registers[1 + 31] = 0x09900000  # ra
    case = struct.pack("<6I69I", 0x31435444, 1, 0x08800000, 0, 0x09FF0000, 0, *registers)
    (directory / "cases.bin").write_bytes(case)


def check_result(path):
    status, address, _, _, v0 = struct.unpack_from("<5I", path.read_bytes())
    if status or address or v0 != EXPECTED_V0:
        raise SystemExit(f"unexpected runtime result: status={status} address={address:#x} v0={v0}")
    print(f"synthetic_return_value={v0}")


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in {"make", "check"}:
        raise SystemExit(f"usage: {sys.argv[0]} make DIRECTORY | check RESULT")
    action = create_fixture if sys.argv[1] == "make" else check_result
    action(Path(sys.argv[2]))
