#!/usr/bin/env python3
"""
Decode a screenshot streamed over the SenseCAP console by the `screenshot`
command (see main/display/screenshot.c) into a PNG.

The device prints, between other log lines:

    SHOT_BEGIN w=480 h=480 cf=RGB888 order=BGR bytes=691200 crc32=deadbeef
    SHOT:<base64>
    SHOT:<base64>
    ...
    SHOT_END

This reads a log/text file (or stdin), extracts the SHOT block (ignoring the
logger's leading timestamp on each line and any interleaved log lines), verifies
the byte count and CRC32, swaps BGR->RGB and writes a PNG using only the Python
standard library (no Pillow).

Usage:
    scripts/decode_screenshot.py <logfile> [-o out.png] [--index N]
    tail -f ~/sensecap_logs/esp32_*.log | scripts/decode_screenshot.py - -o shot.png
"""
import argparse
import base64
import binascii
import re
import struct
import sys
import zlib

BEGIN_RE = re.compile(
    r"SHOT_BEGIN\s+w=(\d+)\s+h=(\d+)\s+cf=(\S+)\s+order=(\S+)\s+bytes=(\d+)\s+crc32=([0-9a-fA-F]+)"
)
DATA_RE = re.compile(r"SHOT:(\S+)")
END_RE = re.compile(r"SHOT_END")


def parse_blocks(lines):
    """Yield (meta, base64_payload) for every complete SHOT block in order."""
    cur = None
    for line in lines:
        m = BEGIN_RE.search(line)
        if m:
            cur = {
                "w": int(m.group(1)),
                "h": int(m.group(2)),
                "cf": m.group(3),
                "order": m.group(4).upper(),
                "bytes": int(m.group(5)),
                "crc32": int(m.group(6), 16),
                "data": [],
            }
            continue
        if cur is None:
            continue
        md = DATA_RE.search(line)
        if md:
            cur["data"].append(md.group(1))
            continue
        if END_RE.search(line):
            yield cur, "".join(cur["data"])
            cur = None


def png_bytes(width, height, rgb):
    """Minimal RGB888 -> PNG encoder (stdlib only)."""
    def chunk(tag, data):
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", binascii.crc32(tag + data) & 0xFFFFFFFF)
        )

    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)  # filter type 0 (None)
        raw.extend(rgb[y * stride : (y + 1) * stride])

    sig = b"\x89PNG\r\n\x1a\n"
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)  # 8-bit, colour type 2 (RGB)
    idat = zlib.compress(bytes(raw), 9)
    return sig + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def main():
    ap = argparse.ArgumentParser(description="Decode a console screenshot dump into a PNG.")
    ap.add_argument("logfile", help="log/text file to read, or - for stdin")
    ap.add_argument("-o", "--out", default="screenshot.png", help="output PNG path")
    ap.add_argument("--index", type=int, default=-1,
                    help="which SHOT block to decode (0-based; default -1 = last)")
    ap.add_argument("--no-swap", action="store_true",
                    help="do not swap byte order even if header says order=BGR")
    args = ap.parse_args()

    src = sys.stdin if args.logfile == "-" else open(args.logfile, "r", errors="replace")
    with src:
        blocks = list(parse_blocks(src))

    if not blocks:
        sys.exit("no complete SHOT_BEGIN..SHOT_END block found")

    try:
        meta, payload = blocks[args.index]
    except IndexError:
        sys.exit(f"block index {args.index} out of range (found {len(blocks)})")

    data = base64.b64decode(payload)
    if len(data) != meta["bytes"]:
        sys.exit(f"byte count mismatch: got {len(data)}, header says {meta['bytes']}")

    crc = binascii.crc32(data) & 0xFFFFFFFF
    if crc != meta["crc32"]:
        sys.exit(f"CRC32 mismatch: computed {crc:08x}, header says {meta['crc32']:08x} "
                 f"(transfer corrupted / log lines dropped)")

    swap = (meta["order"] == "BGR") and not args.no_swap
    if swap:
        mv = bytearray(data)
        mv[0::3], mv[2::3] = data[2::3], data[0::3]
        data = bytes(mv)

    png = png_bytes(meta["w"], meta["h"], data)
    with open(args.out, "wb") as f:
        f.write(png)

    print(f"OK: {meta['w']}x{meta['h']} ({len(blocks)} block(s), used index {args.index}), "
          f"CRC verified -> {args.out} ({len(png)} bytes)")


if __name__ == "__main__":
    main()
