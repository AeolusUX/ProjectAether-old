#!/usr/bin/env python3
"""Prepare the verified UCUS98653 dump on the handheld, using Python stdlib."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import stat
import struct
import tempfile
import time
import zlib

SECTOR = 2048
BATCH = 512
DISC_BYTES = 1605664768
DISC_SHA256 = "283ce922e268033777b0bf609009883a199d0d33f8b3c2e9234d40379a1f958a"


class Ciso:
    def __init__(self, source):
        self.source = source
        size = os.fstat(source.fileno()).st_size
        if size < 24:
            raise ValueError("truncated CISO header")
        magic, header, length, block, version, shift = struct.unpack("<4sIQIBB2x", source.read(24))
        if (magic, length, block, version) != (b"CISO", DISC_BYTES, SECTOR, 1):
            raise ValueError("expected the verified Chains of Olympus CISO v1 layout")
        if shift > 11 or header not in (0, 24):
            raise ValueError("unsupported CISO alignment or header")
        self.shift = shift
        self.count = length // block
        self.end = size
        source.seek(header or 24)
        self.index = source.read((self.count + 1) * 4)
        if len(self.index) != (self.count + 1) * 4:
            raise ValueError("truncated CISO index")
        if not source.tell() <= self.offset(0) <= self.offset(self.count) <= size:
            raise ValueError("invalid CISO index bounds")

    def entry(self, index):
        return struct.unpack_from("<I", self.index, 4 * index)[0]

    def offset(self, index):
        return (self.entry(index) & 0x7FFFFFFF) << self.shift

    def sector(self, index):
        if not 0 <= index < self.count:
            raise ValueError("sector outside disc")
        start = self.offset(index)
        stop = self.offset(index + 1)
        if not 0 < stop - start <= 2 * SECTOR or stop > self.end:
            raise ValueError(f"invalid offset at sector {index}")
        if self.source.tell() != start:
            self.source.seek(start)
        data = self.source.read(stop - start)
        if len(data) != stop - start:
            raise ValueError(f"truncated sector {index}")
        if self.entry(index) & 0x80000000:
            return self.check(data[:SECTOR], index)
        decoder = zlib.decompressobj(-15)
        block = decoder.decompress(data, SECTOR + 1)
        if not decoder.eof:
            raise ValueError(f"incomplete or oversized compressed sector {index}")
        return self.check(block, index)

    @staticmethod
    def check(block, index):
        if len(block) != SECTOR:
            raise ValueError(f"incorrect decoded size at sector {index}")
        return block

    def extent(self, lba, size):
        if not 0 < size <= 1024 * 1024:
            raise ValueError("unsupported ISO metadata extent size")
        return b"".join(self.sector(i) for i in range(lba, lba + (size + SECTOR - 1)//SECTOR))[:size]


def verify_id(image):
    pvd = image.sector(16)
    if pvd[:7] != b"\x01CD001\x01":
        raise ValueError("ISO9660 primary volume descriptor missing")
    lba, _, size = struct.unpack_from("<III", pvd, 158)
    root = image.extent(lba, size)
    pos = 0
    while pos < len(root):
        length = root[pos]
        if not length:
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        row = root[pos:pos + length]
        if len(row) < 34 or row[32] > len(row) - 33:
            raise ValueError("invalid ISO root directory record")
        if row[33:33 + row[32]].split(b";")[0] == b"UMD_DATA.BIN":
            lba, _, size = struct.unpack_from("<III", row, 2)
            disc_id = image.extent(lba, size).split(b"|", 1)[0].replace(b"-", b"")
            if disc_id != b"UCUS98653":
                raise ValueError("expected US Chains of Olympus (UCUS98653)")
            return
        pos += length
    raise ValueError("disc ID metadata missing")


def prepare(path, output):
    with path.open("rb", buffering=1024 * 1024) as source:
        image = Ciso(source)
        verify_id(image)
        print("disc_id=UCUS98653", flush=True)
        if output.exists():
            existing = output.stat()
            if not stat.S_ISREG(existing.st_mode) or existing.st_size != DISC_BYTES:
                raise ValueError("existing ISO has the wrong type or size")
            with output.open("rb") as cached:
                if hashlib.file_digest(cached, "sha256").hexdigest() != DISC_SHA256:
                    raise ValueError("existing ISO failed its SHA-256 check")
            print(f"sha256={DISC_SHA256}\ncache=verified_hit bytes_written=0")
            return
        if shutil.disk_usage(output.parent).free < DISC_BYTES + 64 * 1024 * 1024:
            raise ValueError("need about 1.6 GB of free space on the output volume")
        digest = hashlib.sha256()
        with tempfile.NamedTemporaryFile(dir=output.parent, prefix=".coo-", suffix=".part",
                                         delete=False) as target:
            temporary = Path(target.name)
            try:
                for start in range(0, image.count, BATCH):
                    chunk = b"".join(image.sector(i) for i in range(start, min(start + BATCH, image.count)))
                    target.write(chunk)
                    digest.update(chunk)
                if digest.hexdigest() != DISC_SHA256:
                    raise ValueError("decoded disc does not match the verified ISO SHA-256")
                target.flush()
                os.fsync(target.fileno())
                target.close()
                os.replace(temporary, output)
            finally:
                temporary.unlink(missing_ok=True)
        print(f"sha256={digest.hexdigest()}\ncache=created bytes_written={DISC_BYTES}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cso", type=Path)
    parser.add_argument("iso", type=Path)
    args = parser.parse_args()
    start = time.monotonic()
    try:
        prepare(args.cso, args.iso)
    except (OSError, ValueError, zlib.error) as err:
        parser.exit(1, f"disc preparation: {err}\n")
    print(f"elapsed_seconds={time.monotonic() - start:.2f}")


if __name__ == "__main__":
    main()
