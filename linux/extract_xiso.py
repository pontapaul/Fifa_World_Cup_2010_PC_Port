#!/usr/bin/env python3
"""Extract an Xbox 360 game ISO (XDVDFS / XISO) without extra tools.

Usage: extract_xiso.py <game.iso> <output dir> [--only NAME ...]

Handles both rebuilt images (file system at offset 0) and full disc dumps
(XGD2 / XGD3 game partition offsets).
"""
import argparse
import os
import struct
import sys

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
# Game partition start: rebuilt xiso, XGD2, XGD3, XGD1.
PARTITION_OFFSETS = (0x0, 0xFD90000, 0x2080000, 0x18300000)
ATTR_DIRECTORY = 0x10
CHUNK = 8 * 1024 * 1024


def find_partition(iso):
    for offset in PARTITION_OFFSETS:
        iso.seek(offset + 0x10000)
        if iso.read(len(MAGIC)) == MAGIC:
            return offset
    sys.exit("Not an Xbox 360 ISO: XDVDFS volume descriptor not found.")


def read_directory(iso, partition, sector, size):
    """Yield (name, sector, size, attributes) for one directory table."""
    if size == 0:
        return
    iso.seek(partition + sector * SECTOR)
    table = iso.read(size)
    # Entries form a binary tree; child links are offsets in 4-byte units.
    pending, seen = [0], set()
    while pending:
        pos = pending.pop()
        if pos in seen or pos + 14 > len(table):
            continue
        seen.add(pos)
        left, right, start, length, attributes, name_length = struct.unpack_from(
            "<HHIIBB", table, pos)
        if left == 0xFFFF and right == 0xFFFF and name_length == 0xFF:
            continue  # padding
        name = table[pos + 14:pos + 14 + name_length].decode("latin-1")
        yield name, start, length, attributes
        for link in (left, right):
            if link not in (0, 0xFFFF):
                pending.append(link * 4)


def extract(iso, partition, sector, size, destination, only):
    os.makedirs(destination, exist_ok=True)
    for name, start, length, attributes in sorted(read_directory(iso, partition, sector, size)):
        if not name or name in (".", "..") or "/" in name or "\\" in name:
            sys.exit(f"Refusing unsafe entry name: {name!r}")
        target = os.path.join(destination, name)
        if attributes & ATTR_DIRECTORY:
            if only is None:
                extract(iso, partition, start, length, target, None)
            continue
        if only is not None and name.lower() not in only:
            continue
        if os.path.isfile(target) and os.path.getsize(target) == length:
            continue  # already extracted: lets an interrupted run resume
        print(f"{length:>12}  {os.path.relpath(target)}", flush=True)
        iso.seek(partition + start * SECTOR)
        remaining = length
        with open(target + ".part", "wb") as out:
            while remaining:
                block = iso.read(min(CHUNK, remaining))
                if not block:
                    sys.exit(f"Unexpected end of ISO while reading {name}")
                out.write(block)
                remaining -= len(block)
        os.replace(target + ".part", target)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("iso")
    parser.add_argument("output")
    parser.add_argument("--only", nargs="+", metavar="NAME",
                        help="extract only these root files (e.g. default.xex)")
    args = parser.parse_args()
    only = {name.lower() for name in args.only} if args.only else None
    with open(args.iso, "rb") as iso:
        partition = find_partition(iso)
        iso.seek(partition + 0x10000 + len(MAGIC))
        root_sector, root_size = struct.unpack("<II", iso.read(8))
        extract(iso, partition, root_sector, root_size, args.output, only)
    print("Done.")


if __name__ == "__main__":
    main()
