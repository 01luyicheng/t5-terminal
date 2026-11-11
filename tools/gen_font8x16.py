#!/usr/bin/env python3
"""
生成 8x16 等宽 ASCII 点阵字模（0x20-0x7E，共 95 个字符）。

用法：python3 tools/gen_font8x16.py
产物：apps/t5_terminal/src/font8x16.c

字形取自 DejaVuSansMono 14 px，基线固定在第 13 行，左侧留 1 px。
每个字符渲染进 8x16 的画布，1 bit/px，按行 16 字节/字符。
脚本可重复运行，输出内容稳定（仅注释里带字体路径与字号）。
"""

import os
import sys

from PIL import Image, ImageDraw, ImageFont

FONT_PATH = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
FONT_SIZE = 14
CELL_W = 8
CELL_H = 16
BASELINE = 13
LEFT_PAD = 1
FIRST = 0x20
LAST = 0x7E
THRESHOLD = 128


def render_glyph(ch, font, x_offset):
    """在 16x16 画布上以给定左边距渲染，返回画布与 bbox。"""
    canvas = 16
    img = Image.new("L", (canvas, canvas), 0)
    draw = ImageDraw.Draw(img)
    draw.text((x_offset, BASELINE), ch, font=font, fill=255, anchor="ls")
    bbox = img.point(lambda v: 255 if v >= THRESHOLD else 0).getbbox()
    return img, bbox


def glyph_bitmap(ch, font):
    """把一个字符渲染成 16 行的 8 bit 掩码（bit7 为最左像素）。

    默认左边留 1 px；若该字形本身有 8 px 宽会被右边界裁掉，
    则整体左移 1 px（左边距 0）。这样所有墨迹都落在 8x16 格子里，
    空白字符（0x20）返回全 0。
    """
    img, bbox = render_glyph(ch, font, LEFT_PAD)
    if bbox is not None and bbox[2] > CELL_W:
        img, bbox = render_glyph(ch, font, LEFT_PAD - 1)

    if bbox is not None:
        left, top, right, bottom = bbox
        if left < 0 or top < 0 or right > CELL_W or bottom > CELL_H:
            sys.exit("glyph 0x%02X overflows %dx%d cell: bbox=%s" %
                     (ord(ch), CELL_W, CELL_H, bbox))
        if right - left > CELL_W:
            sys.exit("glyph 0x%02X width %d > %d px" % (ord(ch), right - left, CELL_W))

    px = img.load()
    rows = []
    for y in range(CELL_H):
        bits = 0
        for x in range(CELL_W):
            if px[x, y] >= THRESHOLD:
                bits |= 0x80 >> x
        rows.append(bits)
    return rows


def main():
    if not os.path.exists(FONT_PATH):
        sys.exit("font not found: %s" % FONT_PATH)

    font = ImageFont.truetype(FONT_PATH, FONT_SIZE)

    # 字形宽度检查在 glyph_bitmap() 内完成（每个字符独占 8x16 格子，
    # 前进宽度可以略大于 8 px，但墨迹必须落在 8 px 内）

    bitmaps = []
    for code in range(FIRST, LAST + 1):
        ch = chr(code)
        rows = glyph_bitmap(ch, font)

        # 逐行确认没有越界（位图本身只有 8 列，这里防御未来改参数）
        if len(rows) != CELL_H:
            sys.exit("glyph 0x%02X row count %d" % (code, len(rows)))
        bitmaps.append((code, ch, rows))

    # 空白字符（0x20）必须全 0
    if any(bitmaps[0][2]):
        sys.exit("space glyph is not blank")

    base = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_path = os.path.join(base, "src", "TuyaOpen", "apps", "t5_terminal", "src", "font8x16.c")

    lines = []
    lines.append("/**")
    lines.append(" * @file font8x16.c")
    lines.append(" * @brief 8x16 等宽 ASCII 点阵（0x20-0x7E），由 tools/gen_font8x16.py 生成，勿手改")
    lines.append(" *")
    lines.append(" * 字体：DejaVuSansMono %d px，基线第 %d 行，左留 %d px" % (FONT_SIZE, BASELINE, LEFT_PAD))
    lines.append(" */")
    lines.append("")
    lines.append('#include "font8x16.h"')
    lines.append("")
    lines.append("const uint8_t font8x16_ascii[95][16] = {")
    for code, ch, rows in bitmaps:
        label = "0x%02X" % code
        if ch == " ":
            label += " SPACE"
        elif ch == "\\":
            label += " BACKSLASH"
        else:
            label += " '%s'" % ch
        data = ", ".join("0x%02X" % b for b in rows)
        lines.append("    /* %-14s */ {%s}," % (label, data))
    lines.append("};")
    lines.append("")

    with open(out_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))

    print("wrote %s (%d glyphs, %d bytes each, font %d px)" %
          (out_path, len(bitmaps), CELL_H, FONT_SIZE))


if __name__ == "__main__":
    main()
