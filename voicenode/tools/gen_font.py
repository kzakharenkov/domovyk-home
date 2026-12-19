# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Шрифт для бігучого рядка на SSD1306 (main/font_ua.h): ASCII + українська кирилиця, висота 13 px,
# змінна ширина, монохромний рендер Arial (Windows) через Pillow.
# Запуск: python voicenode/tools/gen_font.py [--show "текст"]
import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

FONT = "C:/Windows/Fonts/arial.ttf"
SIZE = 13
H = 13
CHARS = ("".join(chr(c) for c in range(32, 127)) +
         "АБВГҐДЕЄЖЗИІЇЙКЛМНОПРСТУФХЦЧШЩЬЮЯабвгґдеєжзиіїйклмнопрстуфхцчшщьюя"
         "ЁёЪъЫыЭэ’«»—–…№°")

font = ImageFont.truetype(FONT, SIZE)
ascent, descent = font.getmetrics()
top = ascent - 11          # верхні рядки шрифту порожні — зрізаємо, щоб влізло в H


def glyph(ch):
    w = max(1, int(round(font.getlength(ch))))
    img = Image.new("1", (w + 4, ascent + descent + 2), 0)
    ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=1)
    cols = []
    for x in range(img.width):
        bits = 0
        for y in range(H):
            if top + y < img.height and img.getpixel((x, top + y)):
                bits |= 1 << y
        cols.append(bits)
    # ширина — до останнього непорожнього стовпця + 1 px проміжку (пробіл — за довжиною)
    last = max((i for i, b in enumerate(cols) if b), default=-1)
    n = max(w, last + 2) if ch != " " else max(3, w)
    return cols[:n]


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--show":
        cols = [c for ch in sys.argv[2] for c in glyph(ch)]
        for y in range(H):
            print("".join("#" if c >> y & 1 else "." for c in cols))
        return
    out = ["// Згенеровано voicenode/tools/gen_font.py — не правити вручну",
           "#pragma once", "#include <stdint.h>", "",
           f"#define FONT_H {H}", "",
           "typedef struct { uint16_t cp; uint16_t off; uint8_t w; } FontGlyph;", ""]
    data, index = [], []
    for ch in sorted(set(CHARS), key=ord):
        cols = glyph(ch)
        index.append((ord(ch), len(data), len(cols), ch))
        data += cols
    out.append(f"static const uint16_t kFontCols[{len(data)}] = {{")
    for i in range(0, len(data), 12):
        out.append("    " + ", ".join(f"0x{b:04X}" for b in data[i:i + 12]) + ",")
    out.append("};\n")
    out.append(f"static const FontGlyph kFontGlyphs[{len(index)}] = {{   // за зростанням cp")
    for cp, off, w, ch in index:
        out.append(f"    {{ 0x{cp:04X}, {off}, {w} }},")
    out.append("};")
    dst = Path(__file__).resolve().parents[1] / "main" / "font_ua.h"
    dst.write_text("\n".join(out) + "\n", encoding="utf-8")
    print(f"{dst}: {len(index)} символів, {len(data) * 2} байт")


main()
