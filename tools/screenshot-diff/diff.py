"""Pixel diff for two RGBA8 PNGs (docs/tasks/T7-meshlets.md Step 0's
"Pixel check: a screenshot diff of Culling Off vs GPU"). Python 3.10+, no
packages -- same convention as tools/benchmark-powerbi and tools/gpu-stress.

Decodes/encodes plain (non-interlaced) 8-bit PNGs itself via zlib, since
that is the only format Cerberus-Editor's BenchmarkPanel ever writes
(ScreenshotCapture.cpp -> stb_image_write, RGBA8, filter-per-scanline,
no interlacing) -- not a general-purpose PNG library.

Usage:
    python diff.py before.png after.png [--out diff.png] [--threshold 2]
"""
import argparse
import struct
import sys
import zlib
from pathlib import Path


def read_png(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: not a PNG file")

    offset = 8
    width = height = bit_depth = color_type = None
    idat = bytearray()
    while offset < len(data):
        length = struct.unpack(">I", data[offset:offset + 4])[0]
        chunk_type = data[offset + 4:offset + 8]
        chunk_data = data[offset + 8:offset + 8 + length]
        offset += 8 + length + 4  # skip the trailing CRC

        if chunk_type == b"IHDR":
            width, height, bit_depth, color_type, compression, filter_method, interlace = \
                struct.unpack(">IIBBBBB", chunk_data)
            if compression != 0 or filter_method != 0 or interlace != 0:
                raise ValueError(f"{path}: unsupported IHDR (interlaced or exotic filter/compression)")
            if bit_depth != 8 or color_type not in (2, 6):  # 2 = RGB, 6 = RGBA
                raise ValueError(f"{path}: only 8-bit RGB/RGBA PNGs are supported (got bit_depth={bit_depth}, color_type={color_type})")
        elif chunk_type == b"IDAT":
            idat.extend(chunk_data)
        elif chunk_type == b"IEND":
            break

    if width is None:
        raise ValueError(f"{path}: missing IHDR")

    channels = 4 if color_type == 6 else 3
    raw = zlib.decompress(bytes(idat))
    stride = width * channels
    pixels = bytearray(height * stride)
    previous = bytearray(stride)
    pos = 0
    for row in range(height):
        filter_type = raw[pos]
        pos += 1
        current = bytearray(raw[pos:pos + stride])
        pos += stride
        _unfilter_row(filter_type, current, previous, channels)
        pixels[row * stride:(row + 1) * stride] = current
        previous = current

    if channels == 3:
        # Expand to RGBA (alpha = 255) so callers only ever deal with RGBA8.
        rgba = bytearray(width * height * 4)
        for i in range(width * height):
            rgba[i * 4:i * 4 + 3] = pixels[i * 3:i * 3 + 3]
            rgba[i * 4 + 3] = 255
        pixels = rgba

    return width, height, bytes(pixels)


def _unfilter_row(filter_type: int, current: bytearray, previous: bytes, bpp: int) -> None:
    if filter_type == 0:  # None
        return
    if filter_type == 1:  # Sub
        for i in range(len(current)):
            left = current[i - bpp] if i >= bpp else 0
            current[i] = (current[i] + left) & 0xFF
    elif filter_type == 2:  # Up
        for i in range(len(current)):
            current[i] = (current[i] + previous[i]) & 0xFF
    elif filter_type == 3:  # Average
        for i in range(len(current)):
            left = current[i - bpp] if i >= bpp else 0
            current[i] = (current[i] + (left + previous[i]) // 2) & 0xFF
    elif filter_type == 4:  # Paeth
        for i in range(len(current)):
            left = current[i - bpp] if i >= bpp else 0
            up = previous[i]
            up_left = previous[i - bpp] if i >= bpp else 0
            current[i] = (current[i] + _paeth_predictor(left, up, up_left)) & 0xFF
    else:
        raise ValueError(f"unsupported PNG filter type {filter_type}")


def _paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def write_png(path: Path, width: int, height: int, rgba: bytes) -> None:
    def chunk(chunk_type: bytes, chunk_data: bytes) -> bytes:
        return (struct.pack(">I", len(chunk_data)) + chunk_type + chunk_data
                + struct.pack(">I", zlib.crc32(chunk_type + chunk_data)))

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    stride = width * 4
    raw = bytearray()
    for row in range(height):
        raw.append(0)  # filter type None -- simplest, correct, not size-optimal
        raw.extend(rgba[row * stride:(row + 1) * stride])
    idat = zlib.compress(bytes(raw), level=6)

    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("before", type=Path, help="e.g. the Culling=Off screenshot")
    parser.add_argument("after", type=Path, help="e.g. the Culling=GPU screenshot")
    parser.add_argument("--out", type=Path, default=None, help="path to write a visual diff PNG (default: next to 'after', suffixed _diff.png)")
    parser.add_argument("--threshold", type=int, default=2, help="per-channel abs difference (0-255) above which a pixel counts as 'differing' (default: 2)")
    args = parser.parse_args()

    before_w, before_h, before_pixels = read_png(args.before)
    after_w, after_h, after_pixels = read_png(args.after)
    if (before_w, before_h) != (after_w, after_h):
        print(f"error: size mismatch -- {args.before} is {before_w}x{before_h}, {args.after} is {after_w}x{after_h}", file=sys.stderr)
        return 1

    pixel_count = before_w * before_h
    max_diff = 0
    sum_diff = 0
    differing_pixels = 0
    diff_image = bytearray(pixel_count * 4)
    for i in range(pixel_count):
        base = i * 4
        pixel_max_diff = 0
        for channel in range(3):  # RGB only -- alpha is always 255 for a composite output
            d = abs(before_pixels[base + channel] - after_pixels[base + channel])
            pixel_max_diff = max(pixel_max_diff, d)
            sum_diff += d
        max_diff = max(max_diff, pixel_max_diff)
        if pixel_max_diff > args.threshold:
            differing_pixels += 1
            diff_image[base:base + 3] = bytes((255, 0, 0))
        else:
            # Dim grayscale preview of the unaffected image, so a diff PNG is
            # still readable as "where in the picture" rather than a blank field.
            gray = before_pixels[base]
            diff_image[base:base + 3] = bytes((gray // 3, gray // 3, gray // 3))
        diff_image[base + 3] = 255

    mean_diff = sum_diff / (pixel_count * 3)
    differing_percent = 100.0 * differing_pixels / pixel_count

    print(f"{args.before.name} vs {args.after.name}: {before_w}x{before_h}")
    print(f"  max abs diff (per channel): {max_diff} / 255")
    print(f"  mean abs diff (per channel): {mean_diff:.4f} / 255")
    print(f"  pixels differing by > {args.threshold}: {differing_pixels} / {pixel_count} ({differing_percent:.3f}%)")

    out_path = args.out or args.after.with_name(args.after.stem + "_diff.png")
    write_png(out_path, before_w, before_h, bytes(diff_image))
    print(f"  diff image: {out_path}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
