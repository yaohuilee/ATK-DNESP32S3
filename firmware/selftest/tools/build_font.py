"""Pack GNU Unifont HEX glyphs for the firmware's 16-pixel text renderer."""

import argparse
import gzip
from pathlib import Path
import struct


def gb2312_characters():
    for high in range(0xA1, 0xF8):
        for low in range(0xA1, 0xFF):
            try:
                yield ord(bytes((high, low)).decode("gb2312"))
            except UnicodeDecodeError:
                continue


def build(source, project):
    firmware_sources = {ord(char) for file in (project / "main").glob("*.c")
                        for char in file.read_text(encoding="utf-8") if ord(char) >= 0x80}
    required = firmware_sources | set(range(0x20, 0x7F)) | {0xFFFD}
    wanted = required | set(gb2312_characters()) | set(range(0xA0, 0x100))
    glyphs = {}
    with gzip.open(source, "rt", encoding="ascii") as font:
        for line in font:
            key, pixels = line.strip().split(":", maxsplit=1)
            codepoint = int(key, 16)
            if codepoint not in wanted:
                continue
            rows = bytes.fromhex(pixels)
            if len(rows) == 16:
                rows = b"".join(bytes((row, 0)) for row in rows)
            if len(rows) == 32:
                glyphs[codepoint] = rows

    missing = required - glyphs.keys()
    if missing:
        raise ValueError(f"Missing interface glyphs: {''.join(map(chr, sorted(missing)))}")
    # Each 34-byte record is a little-endian BMP code point and 16 big-endian row masks.
    binary = b"".join(struct.pack("<H", key) + glyphs[key] for key in sorted(glyphs))
    (project / "main" / "font16.bin").write_bytes(binary)
    print(f"Packed {len(glyphs)} glyphs, {len(binary)} bytes, all interface text covered.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="upstream unifont-16.0.04.hex.gz")
    build(parser.parse_args().source, Path(__file__).resolve().parents[1])
