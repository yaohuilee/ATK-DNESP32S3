"""Pack local iNES ROMs into an indexed Flash partition image."""

import argparse
import csv
from pathlib import Path
import re
import struct
import zlib


HEADER = struct.Struct("<8sI")
ENTRY = struct.Struct("<32sIII")
MAX_ENTRIES = 1024
PROJECT = Path(__file__).resolve().parents[1]


def rom_partition():
    with (PROJECT / "partitions.csv").open(encoding="utf-8", newline="") as stream:
        for fields in csv.reader(stream):
            if fields and fields[0].strip() == "fc_roms":
                return int(fields[3].strip(), 0), int(fields[4].strip(), 0)
    raise ValueError("fc_roms partition is missing")


def pack(sources, capacity):
    if not 1 <= len(sources) <= MAX_ENTRIES:
        raise ValueError(f"Expected between 1 and {MAX_ENTRIES} ROMs")
    image = bytearray(HEADER.pack(b"FCROMS1", len(sources)))
    image.extend(bytes(ENTRY.size * len(sources)))
    ids = set()
    for index, source in enumerate(sources):
        name, separator, path = source.partition("=")
        if not separator or not path or not re.fullmatch(r"[A-Za-z0-9_-]{1,31}", name):
            raise ValueError("Provide each ROM as an ASCII id=path")
        if name in ids:
            raise ValueError(f"Duplicate ROM id: {name}")
        ids.add(name)
        data = Path(path).read_bytes()
        if len(data) < 16 or not data.startswith(b"NES\x1a"):
            raise ValueError(f"Invalid iNES header for {name}")
        offset = (len(image) + 15) & ~15
        if offset + len(data) > capacity:
            raise ValueError(f"Adding {name} would exceed the fc_roms partition")
        ENTRY.pack_into(image, HEADER.size + index * ENTRY.size, name.encode("ascii"),
                        offset, len(data), zlib.crc32(data))
        image.extend(bytes([255]) * (offset - len(image)))
        image.extend(data)
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("roms", metavar="ID=ROM", nargs="+")
    parser.add_argument("--output", type=Path, default=PROJECT / "build/fc_roms.bin")
    args = parser.parse_args()
    try:
        address, capacity = rom_partition()
        image = pack(args.roms, capacity)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(image)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(f"{args.output}: {len(image):,} of {capacity:,} bytes; Flash address 0x{address:x}")


if __name__ == "__main__":
    main()
