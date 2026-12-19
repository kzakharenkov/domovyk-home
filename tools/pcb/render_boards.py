# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov, Mykhailo Virych
"""3D-рендери плат для сайту (S3, docs/PUBLICATION-PLAN.md): «3D-модель» до появи справжніх фото.

  python tools/pcb/render_boards.py [плата …]      # без аргументів — усі з BOARDS

Плати не змінюються: кожна копіюється в тимчасову теку, у копію підставляються спрощені моделі
модулів (ESP32 DevKit, HW-125, DS3231, MAX98357A, детектор 230 В, скляні запобіжник і геркон) з
tools/pcb/models3d/ (генерує цей скрипт, VRML) і нові імена бібліотечних моделей KiCad 9, далі
рендер `kicad-cli pcb render` з KiCad 9 (у KiCad 8 цієї команди немає; проєкти відкриваються лише на
читання — у KiCad 9 їх не зберігати, бо KiCad 8 і генератори плат тоді їх не прочитають).
Вихід — site/prototype/dev/<f>-3d.webp (f — як у boardBlock сайту).
"""
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MODELS = os.path.join(ROOT, "tools", "pcb", "models3d")
OUT = os.path.join(ROOT, "site", "prototype", "dev")
KICAD9 = r"C:\Program Files\KiCad\9.0"
CLI = os.path.join(KICAD9, "bin", "kicad-cli.exe")
LIB3D = os.path.join(KICAD9, "share", "kicad", "3dmodels")

# плата → (файл, вихідне ім'я, кут огляду X,Y,Z, масштаб)
BOARDS = {
    "controller": ("hardware/controller/controller.kicad_pcb", "controller", "-40,0,-20", 0.8),
    "controller-s3": ("hardware/controller-s3/controller-s3.kicad_pcb", "controller-s3", "-40,0,-20", 0.8),
    "espnow-spx": ("hardware/espnow-sensor-spx/espnow-spx.kicad_pcb", "espnow-spx", "-40,0,-20", 0.8),
    "espnow-relay": ("hardware/espnow-relay/espnow-relay.kicad_pcb", "espnow-relay", "-45,0,160", 0.6),
}

# моделі, перейменовані в бібліотеці KiCad 9
RENAMED = {
    "JST_XH_B2B-XH-AM_1x02": "JST_XH_B2B-XH-A_1x02",
    "JST_XH_B4B-XH-AM_1x04": "JST_XH_B4B-XH-A_1x04",
    "JST_XH_B6B-XH-AM_1x06": "JST_XH_B6B-XH-A_1x06",
    "VSSOP-10_3x3mm_P0.5mm": "MSOP-10_3x3mm_P0.5mm",
}

# --------------------------------------------------------------------------- VRML
# Одиниця VRML у KiCad — 0,1 дюйма (2,54 мм). Вісь Y моделі — вгору на платі, тобто −Y посадкового
# місця; Z — від верхньої поверхні плати.
U = 2.54

COLORS = {
    "black": (0.08, 0.08, 0.09), "pcb_black": (0.12, 0.12, 0.13), "pcb_blue": (0.10, 0.25, 0.60),
    "pcb_purple": (0.35, 0.15, 0.45), "pcb_green": (0.10, 0.35, 0.15), "metal": (0.78, 0.78, 0.80),
    "gold": (0.85, 0.68, 0.25), "term_green": (0.15, 0.55, 0.25), "term_blue": (0.15, 0.35, 0.75),
    "white": (0.92, 0.92, 0.90), "red": (0.85, 0.10, 0.10), "chip": (0.10, 0.10, 0.11),
    "glass": (0.80, 0.90, 0.95), "copper": (0.80, 0.50, 0.25),
}


class Model:
    def __init__(self):
        self.shapes = []

    def box(self, x0, x1, y0, y1, z0, z1, color, transp=0.0):
        """Прямокутник у координатах посадкового місця, мм (y — як на платі, донизу)."""
        X = [x0 / U, x1 / U]
        Y = [-y0 / U, -y1 / U]
        Z = [z0 / U, z1 / U]
        pts = [(X[i], Y[j], Z[k]) for k in (0, 1) for j in (0, 1) for i in (0, 1)]
        faces = [(0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)]
        self.shapes.append((pts, faces, color, transp))

    def cyl(self, cx, cy, r, z0, z1, color, axis="z", length=None, transp=0.0, n=20):
        """Циліндр: axis "z" — вертикальний (основа cx,cy); "x" — лежить уздовж X від cx до cx+length."""
        pts, faces = [], []
        for i in range(n):
            a = 2 * math.pi * i / n
            if axis == "z":
                pts += [((cx + r * math.cos(a)) / U, -(cy + r * math.sin(a)) / U, z0 / U),
                        ((cx + r * math.cos(a)) / U, -(cy + r * math.sin(a)) / U, z1 / U)]
            else:
                zc = (z0 + z1) / 2
                pts += [(cx / U, -(cy + r * math.cos(a)) / U, (zc + r * math.sin(a)) / U),
                        ((cx + length) / U, -(cy + r * math.cos(a)) / U, (zc + r * math.sin(a)) / U)]
        for i in range(n):
            j = (i + 1) % n
            faces.append((2 * i, 2 * j, 2 * j + 1, 2 * i + 1))
        faces.append(tuple(2 * i for i in range(n))[::-1])
        faces.append(tuple(2 * i + 1 for i in range(n)))
        self.shapes.append((pts, faces, color, transp))

    def write(self, path):
        # формат як у бібліотеці KiCad: матеріали через DEF, грані — лише трикутники
        out = ["#VRML V2.0 utf8\n# Спрощена модель для рендерів сайту (tools/pcb/render_boards.py)\n"]
        for n, (pts, faces, color, transp) in enumerate(self.shapes):
            r, g, b = COLORS[color]
            out.append("Shape {\n\tappearance Appearance {material DEF M%d Material {\n"
                       "\t\tambientIntensity 0.3\n\t\tdiffuseColor %.3f %.3f %.3f\n"
                       "\t\tspecularColor 0.2 0.2 0.2\n\t\temissiveColor 0.0 0.0 0.0\n"
                       "\t\ttransparency %.2f\n\t\tshininess 0.3\n\t\t}\n\t}\n}\n" % (n, r, g, b, transp))
            # фігури опуклі: кожен трикутник обертаємо нормаллю назовні від центру фігури
            c = [sum(p[a] for p in pts) / len(pts) for a in range(3)]
            tris = []
            for f in faces:
                for k in range(1, len(f) - 1):
                    a, b, d = pts[f[0]], pts[f[k]], pts[f[k + 1]]
                    u = [b[i] - a[i] for i in range(3)]
                    v = [d[i] - a[i] for i in range(3)]
                    nrm = [u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]]
                    out_dir = sum(nrm[i] * (a[i] - c[i]) for i in range(3))
                    tris += ([f[0], f[k], f[k + 1], -1] if out_dir >= 0 else [f[0], f[k + 1], f[k], -1])
            out.append("Shape { geometry IndexedFaceSet\n{ creaseAngle 0.50 coordIndex [%s]\ncoord Coordinate { point [%s]}\n}\n"
                       "appearance Appearance{material USE M%d }\n}\n"
                       % (",".join(str(i) for i in tris), ",".join("%.4f %.4f %.4f" % p for p in pts), n))
        open(path, "w", encoding="utf-8").write("".join(out))


def header_socket(m, xs, y, z=8.5):
    """Гніздо 2,54 під рядом штирів xs на рівні y (від плати до модуля)."""
    m.box(min(xs) - 1.27, max(xs) + 1.27, y - 1.27, y + 1.27, 0, z, "black")


def socket_column(m, x, ys, z=8.5):
    m.box(x - 1.27, x + 1.27, min(ys) - 1.27, max(ys) + 1.27, 0, z, "black")


def make_models():
    os.makedirs(MODELS, exist_ok=True)
    Z = 8.5          # висота гнізд
    T = 1.6          # товщина плати модуля

    # ESP32 DevKit V1, 30 виводів: ряди x = ±12.7, y −17.78..17.78; антена — до −Y, USB — до +Y
    m = Model()
    ys = [-17.78 + 2.54 * i for i in range(15)]
    socket_column(m, -12.7, ys, Z)
    socket_column(m, 12.7, ys, Z)
    m.box(-14.15, 14.15, -25.7, 26.9, Z, Z + T, "pcb_black")
    m.box(-9.0, 9.0, -25.7, -0.2, Z + T, Z + T + 0.8, "pcb_black")         # плата WROOM
    m.box(-8.0, 8.0, -18.5, -1.0, Z + T + 0.8, Z + T + 3.2, "metal")       # екран
    m.box(-3.9, 3.9, 21.9, 26.9, Z + T, Z + T + 2.8, "metal")              # micro-USB
    m.box(-11.5, -8.5, 22.0, 25.0, Z + T, Z + T + 1.5, "black")            # кнопки
    m.box(8.5, 11.5, 22.0, 25.0, Z + T, Z + T + 1.5, "black")
    m.box(-2.5, 2.5, 8.0, 13.0, Z + T, Z + T + 1.2, "chip")                # USB-UART
    m.write(os.path.join(MODELS, "ESP32_DevKit_30pin.wrl"))

    # ESP32-S3-DevKitC-1 (контролер S3): ряди x = ±11.43, виводи y 0..53.34; плата −1.57..61.3, антена — до −Y,
    # два USB-C — у кінці +Y (виступають на ~1 мм)
    m = Model()
    ys = [2.54 * i for i in range(22)]
    socket_column(m, -11.43, ys, Z)
    socket_column(m, 11.43, ys, Z)
    m.box(-12.7, 12.7, -1.57, 61.3, Z, Z + T, "pcb_black")
    m.box(-9.0, 9.0, -1.57, 24.0, Z + T, Z + T + 0.8, "pcb_black")         # плата WROOM-1
    m.box(-8.0, 8.0, 6.5, 23.0, Z + T + 0.8, Z + T + 3.2, "metal")         # екран
    m.box(-8.4, -3.6, 54.8, 62.3, Z + T, Z + T + 3.2, "metal")             # USB-C «UART»
    m.box(3.6, 8.4, 54.8, 62.3, Z + T, Z + T + 3.2, "metal")               # USB-C «USB»
    m.box(-11.0, -8.6, 50.0, 53.0, Z + T, Z + T + 1.5, "black")            # кнопки
    m.box(8.6, 11.0, 50.0, 53.0, Z + T, Z + T + 1.5, "black")
    m.box(-2.5, 2.5, 40.0, 45.0, Z + T, Z + T + 1.2, "chip")               # USB-UART
    m.write(os.path.join(MODELS, "ESP32-S3-DevKitC-1.wrl"))

    # microSD HW-125: 6 штирів у ряд y = 0, плата −2.5..44.5, гніздо картки в далекому кінці
    m = Model()
    header_socket(m, [-6.35, 6.35], 0, Z)
    m.box(-14.0, 14.0, -2.5, 44.5, Z, Z + T, "pcb_blue")
    m.box(-7.5, 7.5, 29.5, 44.5, Z + T, Z + T + 1.8, "metal")              # гніздо microSD
    m.box(-6.0, 6.0, 31.0, 46.0, Z + T + 1.8, Z + T + 2.4, "black")         # картка, трохи висунута
    m.box(-4.0, 4.0, 8.0, 13.0, Z + T, Z + T + 1.4, "chip")                # рівні 74LVC125
    m.box(6.0, 10.0, 6.0, 10.0, Z + T, Z + T + 1.3, "chip")                # стабілізатор
    m.write(os.path.join(MODELS, "MicroSD_Module_HW-125.wrl"))

    # DS3231 ZS-042: штирі y = 0, плата −11..11 × −2..37, батарейка CR2032
    m = Model()
    header_socket(m, [-6.35, 6.35], 0, Z)
    m.box(-11.0, 11.0, -2.0, 37.0, Z, Z + T, "pcb_blue")
    m.box(-4.0, 4.0, 5.0, 11.0, Z + T, Z + T + 2.4, "chip")                # DS3231 SO-16
    m.cyl(0, 26.0, 10.0, Z + T, Z + T + 3.4, "metal")                      # тримач CR2032
    m.box(6.0, 9.5, 5.0, 9.0, Z + T, Z + T + 1.0, "chip")                  # AT24C32
    m.write(os.path.join(MODELS, "DS3231_Module_ZS-042.wrl"))

    # MAX98357A: штирі y = 0 (7 шт.), клемник динаміка y ≈ −12.95
    m = Model()
    header_socket(m, [-7.62, 7.62], 0, Z)
    m.box(-8.89, 8.89, -16.51, 2.54, Z, Z + T, "pcb_purple")
    m.box(-2.0, 2.0, -9.0, -5.0, Z + T, Z + T + 0.9, "chip")               # MAX98357A QFN
    m.box(-5.0, 5.0, -16.2, -9.7, Z + T, Z + T + 7.0, "term_green")        # клемник 3,5 мм
    m.write(os.path.join(MODELS, "MAX98357A_Module.wrl"))

    # Детектор 230 В (модуль DAT226): на штирях ~3 мм, плата 15 × 72, клемник AC у кінці y ≈ 62.5
    m = Model()
    zd = 3.0
    m.box(-6.27, 6.27, -1.27, 1.27, 0, zd, "black")                         # пластик штирів
    m.box(-7.5, 7.5, -4.0, 68.0, zd, zd + T, "pcb_blue")
    m.box(-4.5, 4.5, 58.0, 67.5, zd + T, zd + T + 8.5, "term_blue")         # клемник AC
    m.box(-2.6, 2.6, 6.0, 10.6, zd + T, zd + T + 3.5, "white")             # EL817 (DIP-4)
    m.cyl(-3.0, 30.0, 1.6, zd + T + 2.0, zd + T + 2.0, "pcb_green", axis="x", length=6.0)  # заглушка
    m.box(-2.2, 2.2, 22.0, 44.0, zd + T, zd + T + 4.4, "term_green")       # потужний резистор
    m.cyl(0, 50.0, 2.5, zd + T, zd + T + 11.0, "black")                     # електроліт
    m.cyl(4.5, 15.0, 1.5, zd + T, zd + T + 4.0, "red")                      # світлодіод
    m.write(os.path.join(MODELS, "AC_Detector_Module.wrl"))

    # Скляний запобіжник 5×20 без виводів (ковпачки на падах)
    m = Model()
    m.cyl(-10.0, 0.25, 2.6, 0.0, 5.2, "metal", axis="x", length=6.0)
    m.cyl(4.0, 0.25, 2.6, 0.0, 5.2, "metal", axis="x", length=6.0)
    m.cyl(-4.0, 0.25, 2.4, 0.2, 5.0, "glass", axis="x", length=8.0, transp=0.45)
    m.cyl(-4.0, 0.25, 0.25, 2.35, 2.85, "metal", axis="x", length=8.0)      # нитка
    m.write(os.path.join(MODELS, "Fuse_5x20_Bare_SMD.wrl"))

    # Скляний геркон ⌀2,5 × 14, виводи на кроці 20,32
    m = Model()
    m.cyl(3.16, 0, 1.25, 0.6, 3.1, "glass", axis="x", length=14.0, transp=0.4)
    m.cyl(0, 0, 0.3, 1.55, 2.15, "metal", axis="x", length=20.32)
    m.write(os.path.join(MODELS, "Reed_Glass_D2.5mm_L14mm_P20.32mm.wrl"))


CUSTOM = {   # посадкове місце → файл моделі
    "ESP32_DevKit_30pin": "ESP32_DevKit_30pin.wrl",
    "ESP32-S3-DevKitC-1": "ESP32-S3-DevKitC-1.wrl",
    "MicroSD_Module_HW-125": "MicroSD_Module_HW-125.wrl",
    "DS3231_Module_ZS-042": "DS3231_Module_ZS-042.wrl",
    "MAX98357A_Module": "MAX98357A_Module.wrl",
    "AC_Detector_Module": "AC_Detector_Module.wrl",
    "Fuse_5x20_Bare_SMD": "Fuse_5x20_Bare_SMD.wrl",
    "Reed_Glass_D2.5mm_L14mm_P20.32mm": "Reed_Glass_D2.5mm_L14mm_P20.32mm.wrl",
}


# --------------------------------------------------------------------------- плата
def footprint_spans(text):
    """(початок, кінець) кожного (footprint …) верхнього рівня."""
    spans, i = [], 0
    while True:
        i = text.find("\n\t(footprint ", i)
        if i < 0:
            return spans
        i += 2
        depth, j = 0, i
        while True:
            c = text[j]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    break
            elif c == '"':
                j = text.index('"', j + 1)
            j += 1
        spans.append((i, j))
        i = j


def patch_board(text):
    for old, new in RENAMED.items():
        text = text.replace(old, new)
    out, pos = [], 0
    for a, b in footprint_spans(text):
        fp = text[a:b]
        name = re.match(r'\(footprint "(?:[^":]+:)?([^"]+)"', fp).group(1)
        if name in CUSTOM and "(model " not in fp:
            path = os.path.join(MODELS, CUSTOM[name]).replace("\\", "/")
            fp = fp + '\n\t\t(model "%s"\n\t\t\t(offset (xyz 0 0 0))\n\t\t\t(scale (xyz 1 1 1))\n\t\t\t(rotate (xyz 0 0 0))\n\t\t)\n\t' % path
        out.append(text[pos:a])
        out.append(fp)
        pos = b
    out.append(text[pos:])
    return "".join(out)


def trim(path, width=1200, margin=24):
    """Обрізати прозорі поля (з тінню) і зменшити до width — менше для сайту."""
    from PIL import Image
    im = Image.open(path).convert("RGBA")
    box = im.getchannel("A").point(lambda a: 255 if a > 8 else 0).getbbox()
    if box:
        l, t, r, b = box
        im = im.crop((max(l - margin, 0), max(t - margin, 0), min(r + margin, im.width), min(b + margin, im.height)))
    if im.width > width:
        im = im.resize((width, round(im.height * width / im.width)), Image.LANCZOS)
    im.save(os.path.splitext(path)[0] + ".webp", quality=88, method=6)   # сайт — WebP з прозорістю
    os.remove(path)


def render(key):
    src, name, rotate, zoom = BOARDS[key]
    src = os.path.join(ROOT, src)
    tmp = tempfile.mkdtemp(prefix="render-")
    try:
        base = os.path.splitext(os.path.basename(src))[0]
        for ext in (".kicad_pro", ".kicad_dru"):
            p = os.path.splitext(src)[0] + ext
            if os.path.exists(p):
                shutil.copy(p, os.path.join(tmp, base + ext))
        board = os.path.join(tmp, base + ".kicad_pcb")
        open(board, "w", encoding="utf-8").write(patch_board(open(src, encoding="utf-8").read()))
        out = os.path.join(OUT, name + "-3d.png")
        cmd = [CLI, "pcb", "render", "-o", out, "--side", "top", "--rotate", rotate, "--zoom", str(zoom),
               "--perspective", "--quality", "high", "--background", "transparent",
               "-w", "1600", "-h", "1200",
               "-D", "KICAD8_3DMODEL_DIR=" + LIB3D, "-D", "KICAD9_3DMODEL_DIR=" + LIB3D, board]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            print(r.stdout[-2000:], r.stderr[-2000:])
            raise SystemExit("рендер %s не вдався" % key)
        trim(out)
        print("%s → %s" % (key, os.path.relpath(os.path.splitext(out)[0] + ".webp", ROOT)))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    make_models()
    for key in (sys.argv[1:] or BOARDS):
        render(key)


if __name__ == "__main__":
    main()
