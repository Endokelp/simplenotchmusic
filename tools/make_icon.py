"""Writes src/notch.ico: a black pill with five white bars. Standard library only."""
import struct
import zlib
from pathlib import Path

SIZES = (16, 20, 24, 32, 48, 64, 256)
HEIGHTS = (0.34, 0.66, 1.0, 0.66, 0.34)  # of the tallest bar
SAMPLES = 4  # per pixel and axis, for smooth edges


def in_capsule(x, y, left, top, width, height):
    radius = min(width, height) / 2
    dx = max(left + radius - x, 0, x - (left + width - radius))
    dy = max(top + radius - y, 0, y - (top + height - radius))
    return dx * dx + dy * dy <= radius * radius


def pixels(size):
    pill_height = round(size * 0.625)
    pill = (0, (size - pill_height) / 2, size, pill_height)
    bar = max(1, round(size / 16))  # whole pixels keep the small sizes sharp
    left = (size - 9 * bar) // 2
    tallest = pill_height * 0.62
    bars = [(left + 2 * i * bar, (size - max(bar, tallest * h)) / 2, bar, max(bar, tallest * h))
            for i, h in enumerate(HEIGHTS)]
    for y in range(size):
        for x in range(size):
            covered = white = 0
            for sy in range(SAMPLES):
                for sx in range(SAMPLES):
                    px, py = x + (sx + 0.5) / SAMPLES, y + (sy + 0.5) / SAMPLES
                    if in_capsule(px, py, *pill):
                        covered += 1
                        white += any(in_capsule(px, py, *b) for b in bars)
            alpha = round(255 * covered / SAMPLES ** 2)
            shade = round(11 + 244 * white / covered) if covered else 0
            yield shade, shade, shade, alpha


def bitmap(size):
    """A 32-bit DIB as icons store it: bottom-up BGRA followed by an all-clear 1-bit mask."""
    rows = list(pixels(size))
    header = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, 0, 0, 0, 0, 0)
    colour = b"".join(bytes((b, g, r, a))
                      for y in reversed(range(size))
                      for r, g, b, a in rows[y * size:(y + 1) * size])
    mask = bytes((size + 31) // 32 * 4 * size)
    return header + colour + mask


def png(size):
    rows = list(pixels(size))
    raw = b"".join(b"\0" + b"".join(bytes(p) for p in rows[y * size:(y + 1) * size]) for y in range(size))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    images = [png(size) if size == 256 else bitmap(size) for size in SIZES]
    offset = 6 + 16 * len(SIZES)
    directory = struct.pack("<HHH", 0, 1, len(SIZES))
    for size, image in zip(SIZES, images):
        directory += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(image), offset)
        offset += len(image)
    target = Path(__file__).resolve().parent.parent / "src" / "notch.ico"
    target.write_bytes(directory + b"".join(images))
    print(f"wrote {target} ({target.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
