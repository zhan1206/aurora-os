#!/usr/bin/env python3
"""Pixel + serial analysis for the AuroraOS GOP framebuffer proof (v4.7.9).

FIXED (v4.7.9): the framebuffer console used to write every pixel as a 32-bit
BGRA word regardless of the GOP mode.  This script proves that the real
firmware framebuffer now shows a properly laid-out console:

  * decodes the PPM produced by QEMU's QMP ``screendump`` (P6, no PIL needed),
  * checks that the screen is the expected GOP mode and is dominated by the
    black console background with light-grey text and some colored output,
  * checks the glyph geometry (horizontal strokes must stay <= the 8-px font
    width; full-width "rows" would be the signature of a 24bpp buffer being
    written as 32bpp and shearing every scanline),
  * cross-checks the console mode against the serial log and requires the
    kernel's "All Tests Passed (N executed, N recorded, 0 failed)" verdict.

Usage:
    python3 scripts/verify_fb_ppm_analyze.py <shot.ppm> \
        [--serial=scripts/logs/x.log] [--png=scripts/logs/x.png]
"""

import re
import struct
import sys
import zlib


def read_ppm(path):
    with open(path, "rb") as fh:
        data = fh.read()
    if not data.startswith(b"P6"):
        raise ValueError("not a P6 PPM file")
    fields, pos = [], 2
    while len(fields) < 3:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while pos < len(data) and data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(int(data[start:pos]))
    pos += 1  # single whitespace byte after the maxval
    width, height, maxval = fields
    if maxval != 255:
        raise ValueError("only 8-bit PPM files are supported")
    pixels = data[pos:pos + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError("truncated PPM pixel data")
    return width, height, pixels


def write_png(path, width, height, rgb):
    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)  # filter type 0
        raw += rgb[y * stride:(y + 1) * stride]

    def chunk(tag, payload):
        return (struct.pack(">I", len(payload)) + tag + payload +
                struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF))

    out = b"\x89PNG\r\n\x1a\n"
    out += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    out += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    out += chunk(b"IEND", b"")
    with open(path, "wb") as fh:
        fh.write(out)


def main():
    args = [a for a in sys.argv[1:]]
    if not args:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    ppm_path = args[0]
    serial_path = None
    png_path = None
    for arg in args[1:]:
        if arg.startswith("--serial="):
            serial_path = arg.split("=", 1)[1]
        elif arg.startswith("--png="):
            png_path = arg.split("=", 1)[1]

    try:
        width, height, rgb = read_ppm(ppm_path)
    except (OSError, ValueError) as exc:
        print(f"[FAIL] ppm: cannot decode {ppm_path}: {exc}")
        print("RESULT: FAIL (no usable screenshot)")
        return 1

    fails = 0

    def check(name, ok, detail=""):
        nonlocal fails
        if not ok:
            fails += 1
        line = f"[{'PASS' if ok else 'FAIL'}] {name}"
        if detail:
            line += f" ({detail})"
        print(line)

    check("ppm: GOP screendump decoded", width >= 640 and height >= 400,
          f"{width}x{height}")

    total = width * height
    black = 0
    grey = 0
    colored = 0
    row_counts = [0] * height
    max_run = [0] * height

    # A run is a horizontal stretch of non-black pixels: glyph strokes are at
    # most DRM_FONT_WIDTH (8) pixels wide.
    run_streaks = []
    for y in range(height):
        base = y * width * 3
        run = 0
        count = 0
        for x in range(width):
            o = base + x * 3
            r, g, b = rgb[o], rgb[o + 1], rgb[o + 2]
            if r <= 8 and g <= 8 and b <= 8:
                if run:
                    run_streaks.append(run)
                    run = 0
                continue
            count += 1
            run += 1
            hi = max(r, g, b)
            lo = min(r, g, b)
            if hi - lo <= 24:
                grey += 1
            else:
                colored += 1
        if run:
            run_streaks.append(run)
        row_counts[y] = count
        # max run per row is only needed for the shear check
        max_run[y] = 0

    nonblack = grey + colored
    black = total - nonblack

    check("pixels: console background dominates the screen",
          black >= total * 0.60, f"black={black * 100 // total}%")
    check("pixels: console text is rendered (non-black pixels)",
          nonblack >= 1500, f"non-black={nonblack}")
    check("pixels: default light-grey console text present",
          grey >= 500, f"grey={grey}")
    check("pixels: colored boot-banner pixels present",
          colored >= 100, f"colored={colored}")

    # Shear / bpp-mismatch check: with the old fixed-32bpp code a 24bpp GOP
    # buffer produced multi-hundred-pixel smears.  Real 8x16 glyph strokes are
    # 1..8 px wide (letters such as 'm' can touch, so allow a little slack).
    wide_runs = sum(1 for run_len in run_streaks if run_len > 12)
    check("layout: glyph strokes <= 12 px wide (no bpp row shearing)",
          len(run_streaks) > 100 and wide_runs <= len(run_streaks) * 0.02,
          f"runs={len(run_streaks)} wide={wide_runs}")

    # The console is a grid of 16-pixel-tall rows: non-black pixels must appear
    # in several of them, and no single row may be almost entirely filled
    # (that is what a corrupted/aliased framebuffer looks like).
    active_rows = sum(1 for count in row_counts if count >= 4)
    check("layout: console text spans multiple 16-px text rows",
          active_rows >= 40, f"active_rows={active_rows}")
    check("layout: no fully-smeared scanline",
          max(row_counts) <= width * 0.75,
          f"max_row_pixels={max(row_counts)}")

    # Serial cross-check: the console must have announced the same mode and the
    # kernel must have reached the selftest verdict on the GOP framebuffer.
    if serial_path:
        try:
            with open(serial_path, "rb") as fh:
                serial = fh.read().decode("latin-1", "replace")
        except OSError as exc:
            check("serial: log readable", False, str(exc))
            serial = ""

        fb_mode = re.search(
            r"console: framebuffer (\d+)x(\d+) (\d+)bpp pitch=(\d+) fmt=(\d+)",
            serial)
        check("serial: console announced a GOP framebuffer mode",
              fb_mode is not None,
              fb_mode.group(0) if fb_mode else "no 'console: framebuffer' line")
        if fb_mode:
            ok = (int(fb_mode.group(1)) == width and
                  int(fb_mode.group(2)) == height)
            check("serial: announced mode matches the screendump", ok,
                  f"{fb_mode.group(1)}x{fb_mode.group(2)} vs {width}x{height}")

        drm_mode = re.search(
            r"drm: GOP framebuffer (\d+)x(\d+) (\d+)bpp initialized", serial)
        check("serial: DRM adopted the GOP framebuffer", drm_mode is not None,
              drm_mode.group(0) if drm_mode else "no 'drm: GOP framebuffer' line")

        verdict = re.search(
            r"All Tests Passed \((\d+) executed, (\d+) recorded, 0 failed\)",
            serial)
        if verdict:
            executed, recorded = int(verdict.group(1)), int(verdict.group(2))
            check("serial: selftest verdict >= 208 executed, 0 failed",
                  executed >= 208 and recorded == executed,
                  f"{executed} executed / {recorded} recorded")
        else:
            check("serial: selftest verdict present", False,
                  "no 'All Tests Passed (N executed, N recorded, 0 failed)'")
    else:
        check("serial: log supplied for cross-check", False, "no --serial=")

    if png_path:
        try:
            write_png(png_path, width, height, rgb)
            print(f"[INFO] screenshot also written as PNG: {png_path}")
        except OSError as exc:
            print(f"[WARN] cannot write {png_path}: {exc}")

    print(f"[INFO] non-black={nonblack} grey={grey} colored={colored} "
          f"black={black} of {total}")
    if fails:
        print(f"RESULT: FAIL ({fails} check(s) failed)")
        return 1
    print("RESULT: PASS (GOP framebuffer console renders correctly)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
