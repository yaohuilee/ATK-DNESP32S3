"""Generate the project-owned Mapper 0 ROM for the build and display smoke test."""

from pathlib import Path


def main():
    output = Path(__file__).resolve().parents[1] / ".local" / "smoke.nes"
    header = b"NES\x1a" + bytes([1, 1]) + bytes(10)
    program = bytes.fromhex(
        "78 D8 A2 FF 9A E8 8E 00 20 8E 01 20"  # Disable IRQ and rendering, initialize stack.
        " 2C 02 20 10 FB 2C 02 20 10 FB"       # Wait two vblanks.
        " A9 3F 8D 06 20 8E 06 20"            # Select the backdrop palette entry at $3F00.
        " A9 21 8D 07 20 8E 06 20 8E 06 20"   # Set the backdrop, then reset the PPU address.
        " A9 0A 8D 01 20"                      # Enable background rendering.
    )
    loop = 0x8000 + len(program)
    program += bytes([0x4C, loop & 0xFF, loop >> 8])  # JMP to itself.
    prg = program.ljust(0x4000 - 6, b"\xea") + b"\x00\x80" * 3
    output.parent.mkdir(exist_ok=True)
    output.write_bytes(header + prg + bytes(0x2000))
    print(output)


if __name__ == "__main__":
    main()
