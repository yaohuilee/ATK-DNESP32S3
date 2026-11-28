"""Generate a repeatable 320x240 MJPEG clip as length-prefixed JPEG frames."""

from io import BytesIO
from pathlib import Path
import struct

from PIL import Image, ImageDraw, ImageFont


WIDTH, HEIGHT, FRAMES = 320, 240, 90


def make_frame(index, text_font):
    image = Image.new("RGB", (WIDTH, HEIGHT), "#0b1820")
    draw = ImageDraw.Draw(image)
    for x in range(0, WIDTH, 40):
        draw.line((x, 0, x, HEIGHT), fill="#284044")
    for y in range(0, HEIGHT, 24):
        draw.line((0, y, WIDTH, y), fill="#284044")
    for pos, color in enumerate(("white", "yellow", "cyan", "lime", "magenta", "red", "blue", "black")):
        draw.rectangle((pos * 40, 0, pos * 40 + 39, 24), fill=color)
    x = index * 7 % WIDTH
    draw.line((x, 27, x, HEIGHT - 26), fill="white", width=5)
    for lane, color in enumerate(("#f05c49", "#1acbd1", "#efbe4d")):
        offset = (index * (lane * 2 + 4) + lane * 65) % (WIDTH - 58)
        y = 52 + lane * 48
        draw.rectangle((offset, y, offset + 57, y + 22), fill=color, outline="white", width=1)
    draw.rectangle((0, HEIGHT - 24, WIDTH - 1, HEIGHT - 1), fill="#082839")
    draw.text((8, 216), f"FRAME {index + 1:02d}/{FRAMES}    320x240", font=text_font, fill="white")
    stream = BytesIO()
    image.save(stream, "JPEG", quality=68, subsampling="4:2:0", optimize=True)
    return stream.getvalue()


if __name__ == "__main__":
    output = Path(__file__).resolve().parents[1] / "main" / "motion_mjpeg.bin"
    font = ImageFont.load_default(size=15)
    with output.open("wb") as clip:
        clip.write(struct.pack("<I", FRAMES))
        for frame in range(FRAMES):
            jpeg = make_frame(frame, font)
            clip.write(struct.pack("<I", len(jpeg)))
            clip.write(jpeg)
    print(f"{FRAMES} frames, {output.stat().st_size} bytes")
