#!/usr/bin/env python3
"""screen.py - read the text on kern36's framebuffer console from a QEMU screendump.

    python3 kernel/tests/vt/screen.py SCREEN.ppm [SCALE]      # prints the text rows

QEMU's monitor command `screendump FILE` writes the guest's screen as a binary PPM (P6).
The console draws every character with the 8x16 font of kernel/drivers/font8x16.c,
scaled by an integer factor, on a cell grid starting at the top left corner, so each cell
can be matched exactly against the font: the most common colour of a cell is its
background, every other pixel is foreground. The cursor (an underline in the cell's last
two pixel rows) is ignored. A cell that matches no glyph reads as '?'.
"""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
FONT_C = os.path.join(HERE, '..', '..', 'drivers', 'font8x16.c')


def load_font():
    glyphs = {}
    full = {}
    idx = 0
    for line in open(FONT_C):
        m = re.match(r'\s*\{((?:\s*0x[0-9a-fA-F]{2},?){16})\s*\}', line)
        if not m:
            continue
        rows = tuple(int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', m.group(1)))
        ch = chr(0x20 + idx) if idx < 95 else '?'
        idx += 1
        full.setdefault(rows, ch)
        glyphs.setdefault(rows[:14], ch)
    return full, glyphs


FULL, TOP14 = load_font()


def read_ppm(path):
    data = open(path, 'rb').read()
    # header: P6 <ws> W <ws> H <ws> MAX <single ws> pixels
    m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+(\d+)\s', data)
    if not m:
        raise ValueError('not a binary PPM: ' + path)
    w, h = int(m.group(1)), int(m.group(2))
    return w, h, data[m.end():]


def pick_scale(w, h):
    """The console's automatic font scale (kernel/drivers/console.c pick_scale)."""
    if w >= 3840 and h >= 2000:
        return 3
    if w >= 1920 and h >= 1000:
        return 2
    return 1


def text_rows(path, scale=None):
    w, h, px = read_ppm(path)
    s = scale or pick_scale(w, h)
    cols, rows = w // (8 * s), h // (16 * s)
    out = []
    for r in range(rows):
        line = []
        for c in range(cols):
            x0, y0 = c * 8 * s, r * 16 * s
            pix = []
            for y in range(16):
                o = ((y0 + y * s) * w + x0) * 3
                pix.append([px[o + x * s * 3:o + x * s * 3 + 3] for x in range(8)])
            counts = {}
            for row in pix:
                for p in row:
                    counts[p] = counts.get(p, 0) + 1
            bg = max(counts, key=counts.get)
            bits = tuple(sum(0x80 >> x for x in range(8) if pix[y][x] != bg) for y in range(16))
            ch = FULL.get(bits) or TOP14.get(bits[:14]) or '?'
            line.append(ch)
        out.append(''.join(line).rstrip())
    return out


if __name__ == '__main__':
    for l in text_rows(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else None):
        print(l)
