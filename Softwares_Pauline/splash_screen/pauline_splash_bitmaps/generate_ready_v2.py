#!/usr/bin/env python3
"""Generate ready_v2.bmp (128x64, 1 bpp, 1086 bytes) for Pauline 2.42" OLED (/dev/fb0).

Layout:
- Pure black background (0) across the entire left zone (x=0..82) to prevent
  OLED burn-in and maximize contrast with pauline.c's white-on-black text
  (PRINTSCREEN_TRANSPARENT, without PRINTSCREEN_BLACK_FG):
    * Date at (0, 0)  -> "YYYY-MM-DD"
    * Time at (0, 13) -> "HH:MM:SS"
    * "IP:" at (0, 38) and IP address at (0, 51)
- Right panel (x=86..127): crisp 3.5" floppy disk icon in white on black
  (x=86..123, y=3..42) + clean outlined "READY" badge in white on black at
  bottom-right (x=98..127, y=52..62) that avoids colliding with typical IPv4
  strings like "192.168.1.28" (x=0..95).
"""

import os
import struct

WIDTH = 128
HEIGHT = 64

# Compact 4x6 uppercase bitmap font (each row is 4-bit MSB-first)
FONT_4X6 = {
    "A": [0b0110, 0b1001, 0b1111, 0b1001, 0b1001, 0b0000],
    "D": [0b1110, 0b1001, 0b1001, 0b1001, 0b1110, 0b0000],
    "E": [0b1111, 0b1000, 0b1110, 0b1000, 0b1111, 0b0000],
    "I": [0b1110, 0b0100, 0b0100, 0b0100, 0b1110, 0b0000],
    "L": [0b1000, 0b1000, 0b1000, 0b1000, 0b1111, 0b0000],
    "N": [0b1001, 0b1101, 0b1011, 0b1001, 0b1001, 0b0000],
    "P": [0b1110, 0b1001, 0b1110, 0b1000, 0b1000, 0b0000],
    "R": [0b1110, 0b1001, 0b1110, 0b1010, 0b1001, 0b0000],
    "U": [0b1001, 0b1001, 0b1001, 0b1001, 0b0110, 0b0000],
    "Y": [0b1001, 0b1001, 0b0110, 0b0100, 0b0100, 0b0000],
    " ": [0b0000, 0b0000, 0b0000, 0b0000, 0b0000, 0b0000],
}


class Canvas:
    def __init__(self, w=WIDTH, h=HEIGHT):
        self.w = w
        self.h = h
        self.px = [[0] * w for _ in range(h)]

    def set(self, x, y, v=1):
        if 0 <= x < self.w and 0 <= y < self.h:
            self.px[y][x] = 1 if v else 0

    def fill_rect(self, x0, y0, x1, y1, v=1):
        for y in range(max(0, y0), min(self.h, y1 + 1)):
            for x in range(max(0, x0), min(self.w, x1 + 1)):
                self.px[y][x] = 1 if v else 0

    def fill_rounded_rect(self, x0, y0, x1, y1, v=1):
        self.fill_rect(x0, y0, x1, y1, v)
        # 1px chamfered corners for clean OLED look
        for cx, cy in ((x0, y0), (x1, y0), (x0, y1), (x1, y1)):
            self.set(cx, cy, 0 if v else 1)

    def draw_rect(self, x0, y0, x1, y1, v=1):
        for x in range(x0, x1 + 1):
            self.set(x, y0, v)
            self.set(x, y1, v)
        for y in range(y0, y1 + 1):
            self.set(x0, y, v)
            self.set(x1, y, v)

    def draw_text_4x6(self, x, y, text, v=1, spacing=1):
        cx = x
        for ch in text:
            glyph = FONT_4X6.get(ch.upper(), FONT_4X6[" "])
            for gy, row in enumerate(glyph):
                for gx in range(4):
                    if (row >> (3 - gx)) & 1:
                        self.set(cx + gx, y + gy, v)
            cx += 4 + spacing

    def to_bmp_1bpp(self):
        # Strictly 1086 bytes matching bmp_file.c & original ready.bmp:
        # 14 (BITMAPFILEHEADER) + 40 (BITMAPINFOHEADER) + 8 (palette) + 1024 (pixels)
        file_header = struct.pack("<HIHHI", 0x4D42, 1086, 0, 0, 62)
        info_header = struct.pack(
            "<IiiHHIIiiII",
            40,          # biSize
            self.w,      # biWidth = 128
            self.h,      # biHeight = 64 (bottom-up)
            1,           # biPlanes
            1,           # biBitCount = 1 bpp
            0,           # biCompression = BI_RGB
            1024,        # biSizeImage = 64 * 16
            0,           # biXPelsPerMeter
            0,           # biYPelsPerMeter
            2,           # biClrUsed
            2,           # biClrImportant
        )
        # Palette: 0 = black (0,0,0,0), 1 = white (255,255,255,0)
        palette = struct.pack("<BBBBBBBB", 0, 0, 0, 0, 255, 255, 255, 0)

        rows = bytearray()
        for y in range(self.h - 1, -1, -1):  # bottom-up
            for bx in range(self.w // 8):
                byte = 0
                for bit in range(8):
                    if self.px[y][bx * 8 + bit]:
                        byte |= 1 << (7 - bit)
                rows.append(byte)

        data = file_header + info_header + palette + bytes(rows)
        assert len(data) == 1086, f"Expected 1086 bytes, got {len(data)}"
        return data


def draw_floppy_icon(c, ox, oy):
    """Draw a crisp 38x40 3.5-inch floppy disk icon in white on black."""
    w, h = 38, 40
    x0, y0 = ox, oy
    x1, y1 = ox + w - 1, oy + h - 1
    chamfer = 5

    # Outer shell border with top-right 45-deg chamfer
    for x in range(x0, x1 - chamfer + 1):
        c.set(x, y0, 1)
    for i in range(chamfer + 1):
        c.set(x1 - chamfer + i, y0 + i, 1)
    for y in range(y0 + chamfer, y1 + 1):
        c.set(x1, y, 1)
    for x in range(x0, x1 + 1):
        c.set(x, y1, 1)
    for y in range(y0, y1 + 1):
        c.set(x0, y, 1)

    # Second inner border on left/bottom/right for bolder silhouette on 2.42" OLED
    for y in range(y0 + 1, y1):
        c.set(x0 + 1, y, 1)
    for x in range(x0 + 1, x1):
        c.set(x, y1 - 1, 1)
    for y in range(y0 + chamfer, y1):
        c.set(x1 - 1, y, 1)

    # Top metal shutter (solid white block with black rectangular window)
    sx0, sy0 = x0 + 8, y0 + 1
    sx1, sy1 = x0 + 27, y0 + 13
    c.fill_rect(sx0, sy0, sx1, sy1, 1)
    # Shutter cut-out window (black)
    c.fill_rect(x0 + 20, y0 + 3, x0 + 24, y0 + 11, 0)
    # Subtle vertical shutter line
    for y in range(sy0, sy1 + 1):
        c.set(sx0 + 2, y, 0)

    # Bottom-left write-protect hole (tiny white outline square)
    c.draw_rect(x0 + 3, y1 - 6, x0 + 5, y1 - 4, 1)

    # Bottom recessed label area (white outline + decorative lines)
    lx0, ly0 = x0 + 7, y0 + 19
    lx1, ly1 = x1 - 5, y1 - 2
    c.draw_rect(lx0, ly0, lx1, ly1, 1)
    # Label top header bar
    c.fill_rect(lx0 + 1, ly0 + 1, lx1 - 1, ly0 + 3, 1)
    # Subtle horizontal ruled lines inside label
    for x in range(lx0 + 3, lx1 - 2):
        c.set(x, ly0 + 7, 1)
        c.set(x, ly0 + 11, 1)
        c.set(x, ly0 + 15, 1)


def build_ready_v2():
    c = Canvas()

    # 1. Left panel (x=0..82): 100% pure black (0) for white-on-black text
    #    drawn by pauline.c (date, time, "IP:", IPv4 address).

    # 2. Right panel: 3.5" floppy disk icon in white on black (x=86..123, y=3..42)
    draw_floppy_icon(c, ox=86, oy=3)

    # 3. Bottom-right "READY" badge in white on black (x=98..127, y=52..62)
    #    Starts at x=98 so even a 12-char IP ("192.168.1.28", x=0..95) keeps a 2px black gap.
    c.draw_rect(98, 52, 127, 62, 1)
    # 1px chamfered corners on the outline
    for cx, cy in ((98, 52), (127, 52), (98, 62), (127, 62)):
        c.set(cx, cy, 0)
    # "READY" in 4x6 font: 5*4 + 4*1 = 24px wide -> centered at x=101, y=55
    c.draw_text_4x6(101, 55, "READY", v=1, spacing=1)

    return c


def main():
    out_dir = os.path.dirname(os.path.abspath(__file__))
    out_path = os.path.join(out_dir, "ready_v2.bmp")
    canvas = build_ready_v2()
    bmp_bytes = canvas.to_bmp_1bpp()
    with open(out_path, "wb") as f:
        f.write(bmp_bytes)
    print(f"Wrote {out_path} ({len(bmp_bytes)} bytes)")


if __name__ == "__main__":
    main()
