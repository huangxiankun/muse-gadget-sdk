#!/usr/bin/env python3
# SPDX-License-Identifier:: Apache-2.0
"""Generate the pixel-art dog emoji pack for the device's SPIFFS assets.

Draws a little shiba-style dog at 32x32 logical pixels (scaled 4x to the
128x128 display size) and writes animated GIFs with the ASCII names the
firmware maps system modes to (components/muse/muse_emoji.c). Pure Python:
no Pillow/imagemagick needed, the GIF encoder and a round-trip decoder are
included; gifsicle --info is the independent parser check.

Usage:
    python3 tools/muse/gen_dog_emoji.py [--out assets/xiaoling] [--preview PNG]

The dog palette and poses live in the tables below; edit them and re-run.
"""

import argparse
import pathlib
import struct
import sys

SIZE = 128          # output GIF size
GRID = 32           # logical pixel grid, scaled up
SCALE = SIZE // GRID

# index: (r, g, b); 0 is transparent
PALETTE = [
    (0, 0, 0),        # 0 transparent
    (74, 44, 26),     # 1 outline brown
    (232, 161, 84),   # 2 shiba orange
    (201, 127, 61),   # 3 darker orange
    (245, 227, 195),  # 4 cream
    (220, 192, 148),  # 5 cream shade
    (34, 24, 18),     # 6 near-black (eyes/nose)
    (255, 255, 255),  # 7 white
    (242, 169, 162),  # 8 blush
    (232, 116, 138),  # 9 tongue pink
    (255, 92, 92),    # 10 red
    (255, 212, 94),   # 11 yellow
    (124, 199, 255),  # 12 blue
    (20, 15, 34),     # 13 dark purple
    (111, 227, 193),  # 14 teal
    (185, 179, 201),  # 15 grey
]

C_TRANS, C_OUT, C_BODY, C_SHADE, C_CREAM, C_CREAM2, C_DARK, C_WHITE = 0, 1, 2, 3, 4, 5, 6, 7
C_BLUSH, C_TONGUE, C_RED, C_YELLOW, C_BLUE, C_NIGHT, C_TEAL, C_GREY = 8, 9, 10, 11, 12, 13, 14, 15


# ---- tiny canvas ----

def blank():
    return [[C_TRANS] * GRID for _ in range(GRID)]


def px(g, x, y, c):
    if 0 <= x < GRID and 0 <= y < GRID:
        g[y][x] = c


def rect(g, x0, y0, x1, y1, c):
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            px(g, x, y, c)


def ell(g, cx, cy, rx, ry, c):
    for y in range(GRID):
        for x in range(GRID):
            if ((x - cx) / rx) ** 2 + ((y - cy) / ry) ** 2 <= 1.05:
                g[y][x] = c


def tri(g, rows, c):
    """rows: list of (y, x0, x1) spans."""
    for y, x0, x1 in rows:
        rect(g, x0, y, x1, y, c)


# ---- overlays ----

def z_at(g, x, y):
    rect(g, x, y, x + 2, y, C_YELLOW)
    px(g, x + 1, y + 1, C_YELLOW)
    rect(g, x, y + 2, x + 2, y + 2, C_YELLOW)


def question_at(g, x, y):
    rect(g, x, y, x + 1, y, C_YELLOW)
    px(g, x + 2, y + 1, C_YELLOW)
    px(g, x + 1, y + 2, C_YELLOW)
    px(g, x + 1, y + 4, C_YELLOW)


def drop_at(g, x, y):
    px(g, x, y, C_BLUE)
    px(g, x, y - 1, C_BLUE)
    rect(g, x - 1, y + 1, x + 1, y + 2, C_BLUE)


def note_at(g, x, y):
    rect(g, x, y, x, y + 2, C_WHITE)
    px(g, x + 1, y, C_WHITE)
    px(g, x - 1, y + 3, C_WHITE)
    px(g, x - 1, y + 2, C_WHITE)
    px(g, x - 2, y + 3, C_WHITE)


def sparkle_at(g, x, y):
    px(g, x, y, C_WHITE)
    px(g, x - 1, y, C_WHITE)
    px(g, x + 1, y, C_WHITE)
    px(g, x, y - 1, C_YELLOW)
    px(g, x, y + 1, C_YELLOW)


def heart_at(g, x, y):
    rect(g, x - 1, y, x, y, C_RED)
    rect(g, x + 1, y, x + 2, y, C_RED)
    rect(g, x - 1, y + 1, x + 2, y + 1, C_RED)
    px(g, x, y + 2, C_RED)
    px(g, x, y - 1, C_RED)


def waves_at(g, side):
    xs = (27, 29) if side else (2, 4)
    for i, x in enumerate(xs):
        h = 3 + i * 2
        rect(g, x, 11 - h // 2, x, 11 + h // 2, C_TEAL)


def bang_at(g):
    rect(g, 22, 3, 22, 8, C_RED)
    rect(g, 21, 2, 23, 3, C_RED)


# ---- the dog ----

def ears(g, kind, dx):
    if kind == "down":
        for side in (-1, 1):
            x = 16 + dx + side * 7
            rect(g, x - 1, 5, x + 1, 12, C_BODY)
            px(g, x, 6, C_CREAM)
            px(g, x, 7, C_CREAM)
        return
    rows = [
        (1, 11, 12), (2, 10, 13), (3, 9, 13), (4, 8, 13),
        (5, 8, 13), (6, 8, 14), (7, 8, 14),
    ]
    if kind == "fly":
        rows = [(y - 2, x0, x1) for y, x0, x1 in rows]
    if kind == "perk":
        rows = [(y - 1, x0, x1) for y, x0, x1 in rows]
    for side in (-1, 1):
        span = [(y, 31 - x1 if side > 0 else x0, 31 - x0 if side > 0 else x1)
                for y, x0, x1 in rows]
        tri(g, span, C_BODY)
        # inner ear
        for y, x0, x1 in span:
            mid = (x0 + x1) // 2
            if y <= 5 and kind != "perk":
                px(g, mid, y, C_CREAM)
            if y <= 4 and kind == "perk":
                px(g, mid, y, C_CREAM)


def eyes(g, kind, dx):
    lx, rx = 11 + dx, 21 + dx
    if kind == "closed":
        rect(g, lx - 1, 10, lx + 1, 10, C_DARK)
        rect(g, rx - 1, 10, rx + 1, 10, C_DARK)
    elif kind == "happy":
        for x in (lx - 1, lx + 1):
            px(g, x, 10, C_DARK)
        px(g, lx, 9, C_DARK)
        for x in (rx - 1, rx + 1):
            px(g, x, 10, C_DARK)
        px(g, rx, 9, C_DARK)
    elif kind == "wide":
        rect(g, lx - 1, 8, lx + 1, 10, C_DARK)
        rect(g, rx - 1, 8, rx + 1, 10, C_DARK)
        px(g, lx, 9, C_WHITE)
        px(g, rx, 9, C_WHITE)
    elif kind == "up":
        rect(g, lx - 1, 8, lx + 1, 9, C_DARK)
        rect(g, rx - 1, 8, rx + 1, 9, C_DARK)
        px(g, lx, 8, C_WHITE)
        px(g, rx, 8, C_WHITE)
    elif kind == "x":
        for x, y in ((lx - 1, 9), (lx + 1, 11), (lx + 1, 9), (lx - 1, 11)):
            px(g, x, y, C_DARK)
        for x, y in ((rx - 1, 9), (rx + 1, 11), (rx + 1, 9), (rx - 1, 11)):
            px(g, x, y, C_DARK)
    elif kind == "half":
        rect(g, lx - 1, 9, lx + 1, 10, C_DARK)
        rect(g, rx - 1, 9, rx + 1, 10, C_DARK)
        px(g, lx, 9, C_WHITE)
        px(g, rx, 9, C_WHITE)
    else:  # open
        rect(g, lx - 1, 9, lx, 10, C_DARK)
        rect(g, rx, 9, rx + 1, 10, C_DARK)
        px(g, lx, 9, C_WHITE)
        px(g, rx + 1, 9, C_WHITE)


def mouth(g, kind, dx):
    cx = 16 + dx
    if kind == "smile":
        rect(g, cx - 1, 14, cx + 1, 14, C_DARK)
        px(g, cx - 2, 13, C_DARK)
        px(g, cx + 2, 13, C_DARK)
    elif kind == "open":
        rect(g, cx - 2, 14, cx + 2, 15, C_DARK)
        rect(g, cx - 1, 15, cx + 1, 16, C_TONGUE)
    elif kind == "big":
        rect(g, cx - 3, 13, cx + 3, 16, C_DARK)
        rect(g, cx - 2, 15, cx + 2, 16, C_TONGUE)
    elif kind == "tongue":
        rect(g, cx - 1, 14, cx + 1, 14, C_DARK)
        rect(g, cx, 15, cx + 1, 17, C_TONGUE)
    elif kind == "sad":
        rect(g, cx - 1, 15, cx + 1, 15, C_DARK)
        px(g, cx - 2, 16, C_DARK)
        px(g, cx + 2, 16, C_DARK)
    else:  # line
        rect(g, cx - 1, 14, cx + 1, 14, C_DARK)


def tail(g, kind, dy):
    if kind == "wrap":
        ell(g, 24, 26 + dy, 3, 3, C_SHADE)
        ell(g, 24, 26 + dy, 1, 1, C_CREAM)
        return
    off = 0
    if kind == "l":
        off = -2
    if kind == "r":
        off = 2
    ell(g, 25 + off, 19 + dy, 3, 2, C_SHADE)
    px(g, 26 + off, 18 + dy, C_CREAM)
    px(g, 27 + off, 18 + dy, C_CREAM)


def dog(ear="up", eye="open", m="line", tl="l", dx=0, dy=0,
        blush=False, lie=False, body=C_BODY):
    g = blank()
    if lie:
        ell(g, 16 + dx, 26 + dy, 10, 4, body)
        ell(g, 16 + dx, 27 + dy, 6, 2, C_CREAM)
        ell(g, 16 + dx, 15 + dy, 8, 6, body)
        ell(g, 16 + dx, 17 + dy, 4, 3, C_CREAM)
        rect(g, 15 + dx, 14 + dy, 17 + dx, 15 + dy, C_DARK)
        ears(g, ear, dx)
        eyes(g, eye, dx)
        mouth(g, m, dx)
        tail(g, "wrap" if tl in ("l", "r") else tl, dy)
    else:
        ell(g, 16 + dx, 24 + dy, 8, 5, body)
        ell(g, 16 + dx, 25 + dy, 5, 3, C_CREAM)
        for lx in (12, 19):
            rect(g, lx + dx, 25 + dy, lx + 2 + dx, 29 + dy, body)
            rect(g, lx + dx, 29 + dy, lx + 2 + dx, 29 + dy, C_CREAM)
        ell(g, 16 + dx, 11 + dy, 8, 7, body)
        ell(g, 16 + dx, 13 + dy, 4, 3, C_CREAM)
        rect(g, 15 + dx, 11 + dy, 17 + dx, 12 + dy, C_DARK)
        ears(g, ear, dx)
        eyes(g, eye, dx)
        mouth(g, m, dx)
        tail(g, tl, dy)
    if blush:
        px(g, 9 + dx, 14 + dy, C_BLUSH)
        px(g, 10 + dx, 14 + dy, C_BLUSH)
        px(g, 21 + dx, 14 + dy, C_BLUSH)
        px(g, 22 + dx, 14 + dy, C_BLUSH)
    return g


# ---- the 16 animations: name -> (delay_cs, [grid, ...]) ----

def frames():
    f = {}

    f["boot"] = (18, [dog(ear="down", eye="closed", m="line", tl="wrap", lie=True),
                      dog(ear="up", eye="half", m="line", tl="l"),
                      dog(ear="up", eye="open", m="smile", tl="l", blush=True)])

    idle = []
    for i in range(4):
        g = dog(ear="up", eye="closed" if i == 2 else "open",
                m="smile", tl="l" if i % 2 == 0 else "r", blush=True)
        idle.append(g)
    f["idle"] = (15, idle)

    listen = []
    for dx in (0, 1):
        g = dog(ear="perk", eye="wide", m="line", tl="l", dx=dx)
        waves_at(g, dx == 1)
        listen.append(g)
    f["listening"] = (20, listen)

    think = []
    for i in range(2):
        g = dog(ear="down", eye="up", m="line", tl="wrap")
        rect(g, 18, 17, 20, 19, C_CREAM)      # paw to chin
        question_at(g, 23, 3 + i * 2)
        think.append(g)
    f["thinking"] = (26, think)

    speak = []
    for i in range(2):
        g = dog(ear="up", eye="happy", m="open" if i == 0 else "tongue", tl="r", blush=True)
        note_at(g, 25 if i == 0 else 24, 6 if i == 0 else 8)
        speak.append(g)
    f["speaking"] = (13, speak)

    err = []
    for i in range(3):
        g = dog(ear="down", eye="x", m="sad", tl="wrap")
        drop_at(g, 24, 5 + i * 3)
        err.append(g)
    f["error"] = (18, err)

    off = []
    for i in range(3):
        g = dog(ear="down", eye="closed", m="line", tl="wrap", lie=True)
        z_at(g, 24 - i, 4 - i * 2)
        if i > 0:
            z_at(g, 25, 9)
        off.append(g)
    f["off"] = (30, off)

    happy = []
    for i in range(2):
        g = dog(ear="fly" if i else "perk", eye="happy", m="tongue",
                tl="l" if i else "r", dy=-2 if i else 0, blush=True)
        sparkle_at(g, 5, 6)
        sparkle_at(g, 26, 8)
        happy.append(g)
    f["happy"] = (13, happy)

    run = []
    for i in range(2):
        g = dog(ear="fly" if i else "perk", eye="open", m="open", tl="r", dx=2, dy=1)
        for lx in (12, 19):
            rect(g, lx + 2, 25 + (i and lx == 12) - (i and lx == 19),
                 lx + 4, 28 + (i and lx == 12) - (i and lx == 19), C_BODY)
        run.append(g)
    f["extra1"] = (10, run)

    wag = []
    for i in range(2):
        g = dog(ear="perk", eye="happy", m="smile", tl="l" if i else "r", blush=True)
        heart_at(g, 25, 5)
        wag.append(g)
    f["extra2"] = (10, wag)

    bark = []
    for i in range(2):
        g = dog(ear="perk", eye="wide", m="big" if i else "line", tl="l")
        if i:
            bang_at(g)
        bark.append(g)
    f["extra3"] = (12, bark)

    pretty = []
    for i in range(2):
        g = dog(ear="perk", eye="happy", m="tongue", tl="r", blush=True)
        heart_at(g, 24, 4 + i * 2)
        pretty.append(g)
    f["extra4"] = (20, pretty)

    curl = []
    for i in range(2):
        g = dog(ear="down", eye="closed", m="line", tl="wrap", lie=True, body=C_SHADE)
        z_at(g, 23 - i, 5)
        curl.append(g)
    f["extra5"] = (30, curl)

    jump = []
    for dy in (0, -3, -1):
        g = dog(ear="fly", eye="happy", m="tongue", tl="r", dy=dy, blush=True)
        jump.append(g)
    f["extra6"] = (12, jump)

    tilt = []
    for dx in (0, -1):
        g = dog(ear="perk", eye="wide", m="smile", tl="l", dx=dx, blush=True)
        waves_at(g, False)
        tilt.append(g)
    f["extra7"] = (20, tilt)

    zoom = []
    for i in range(2):
        g = dog(ear="fly" if i else "perk", eye="happy", m="open", tl="r", dx=1, blush=True)
        for x in (2, 5):
            rect(g, x, 8 + i * 2, x + 1, 12 + i * 2, C_TEAL)
            rect(g, 28 - x, 7 - i, 29 - x, 11 - i, C_TEAL)
        zoom.append(g)
    f["extra8"] = (11, zoom)

    return f


# ---- GIF encoding ----

def lzw_encode(data, min_code_size):
    clear = 1 << min_code_size
    end = clear + 1
    out = []
    bitbuf = 0
    bitcnt = 0

    def emit(code, width):
        nonlocal bitbuf, bitcnt
        bitbuf |= code << bitcnt
        bitcnt += width
        while bitcnt >= 8:
            out.append(bitbuf & 0xFF)
            bitbuf >>= 8
            bitcnt -= 8

    table = {bytes([i]): i for i in range(clear)}
    next_code = end + 1
    width = min_code_size + 1
    emit(clear, width)
    cur = b""
    for b in data:
        if not cur:
            cur = bytes([b])
            continue
        nxt = cur + bytes([b])
        if nxt in table:
            cur = nxt
        else:
            emit(table[cur], width)
            if next_code < 4096:
                table[nxt] = next_code
                next_code += 1
                # The decoder's dictionary trails ours by one add, so its
                # width grows one code later: widen only past the power of two.
                if next_code > (1 << width) and width < 12:
                    width += 1
            else:
                emit(clear, width)
                table = {bytes([i]): i for i in range(clear)}
                next_code = end + 1
                width = min_code_size + 1
            cur = bytes([b])
    if cur:
        emit(table[cur], width)
    emit(end, width)
    if bitcnt:
        out.append(bitbuf & 0xFF)
    return bytes(out)


def gif(frames_pixels, delay_cs):
    n = len(PALETTE)
    min_code_size = 4
    out = bytearray(b"GIF89a")
    out += struct.pack("<HHBBB", SIZE, SIZE,
                       0x80 | 0x70 | (min_code_size - 1), 0, 0)
    for r, g, b in PALETTE:
        out += bytes((r, g, b))
    out += b"\x21\xFF\x0BNETSCAPE2.0\x03\x01\x00\x00\x00"
    for grid in frames_pixels:
        flat = bytearray()
        for row in grid:
            line = bytearray()
            for x in row:
                line.extend([x] * SCALE)
            for _ in range(SCALE):
                flat.extend(line)
        out += b"\x21\xF9\x04" + bytes(((2 << 2) | 1,)) + \
            struct.pack("<H", delay_cs) + bytes((C_TRANS, 0))
        out += b"\x2C" + struct.pack("<HHHHB", 0, 0, SIZE, SIZE, 0)
        out.append(min_code_size)
        data = lzw_encode(bytes(flat), min_code_size)
        for i in range(0, len(data), 255):
            chunk = data[i:i + 255]
            out.append(len(chunk))
            out += chunk
        out.append(0)
    out.append(0x3B)
    return bytes(out)


# ---- decoder for the self-test ----

def lzw_decode(data, min_code_size, expected_len):
    clear = 1 << min_code_size
    end = clear + 1
    bitpos = 0
    total_bits = len(data) * 8

    def read(width):
        nonlocal bitpos
        if bitpos + width > total_bits:
            return None
        v = 0
        for i in range(width):
            byte = data[(bitpos + i) // 8]
            v |= ((byte >> ((bitpos + i) % 8)) & 1) << i
        bitpos += width
        return v

    table = {i: bytes([i]) for i in range(clear)}
    next_code = end + 1
    width = min_code_size + 1
    out = bytearray()
    prev = None
    while True:
        code = read(width)
        if code is None or code == end:
            break
        if code == clear:
            table = {i: bytes([i]) for i in range(clear)}
            next_code = end + 1
            width = min_code_size + 1
            prev = None
            continue
        if prev is None:
            entry = table[code]
        elif code in table:
            entry = table[code]
            table[next_code] = prev + table[code][:1]
            next_code += 1
        elif code == next_code:
            entry = prev + prev[:1]
            table[next_code] = entry
            next_code += 1
        else:
            raise ValueError("bad LZW code")
        out += entry
        prev = entry
        if next_code == (1 << width) and width < 12:
            width += 1
    if len(out) != expected_len:
        raise ValueError(f"decoded {len(out)} bytes, expected {expected_len}")
    return bytes(out)


def roundtrip(frames_pixels, blob):
    # re-parse our own GIF: crude but checks header, one frame list, LZW data
    pos = 13 + len(PALETTE) * 3 + 19  # header + GCT + netscape ext
    for grid in frames_pixels:
        assert blob[pos] == 0x21 and blob[pos + 1] == 0xF9
        pos += 8
        assert blob[pos] == 0x2C
        pos += 10
        mcs = blob[pos]
        pos += 1
        data = bytearray()
        while True:
            n = blob[pos]
            pos += 1
            if n == 0:
                break
            data += blob[pos:pos + n]
            pos += n
        flat = lzw_decode(bytes(data), mcs, SIZE * SIZE)
        want = bytearray()
        for row in grid:
            line = bytearray()
            for x in row:
                line.extend([x] * SCALE)
            for _ in range(SCALE):
                want.extend(line)
        assert flat == bytes(want), "round-trip mismatch"


def png_preview(first_frames, path):
    rows = []
    tile = SIZE
    for gy in range(4):
        for y in range(tile):
            row = bytearray()
            for gx in range(4):
                grid = first_frames[gy * 4 + gx]
                for x in range(GRID):
                    r, g, b = PALETTE[grid[y // SCALE][x]]
                    row += bytes((r, g, b)) * SCALE
            rows.append(bytes((0,)) + bytes(row))
    import zlib
    raw = b"".join(rows)
    def chunk(tag, data):
        c = tag + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c))
    out = b"\x89PNG\r\n\x1a\n" + \
        chunk(b"IHDR", struct.pack(">IIBBBBB", tile * 4, tile * 4, 8, 2, 0, 0, 0)) + \
        chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="assets/xiaoling")
    ap.add_argument("--preview", default="/tmp/dog_emoji_preview.png")
    args = ap.parse_args()
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    pack = frames()
    firsts = []
    for name, (delay, grids) in pack.items():
        blob = gif(grids, delay)
        roundtrip(grids, blob)
        (out / f"{name}.gif").write_bytes(blob)
        firsts.append(grids[0])
        print(f"{name}.gif: {len(grids)} frames, {len(blob)} bytes")
    png_preview(firsts, args.preview)
    print(f"preview: {args.preview}")
    print("round-trip decode OK for every frame")


if __name__ == "__main__":
    sys.exit(main())
