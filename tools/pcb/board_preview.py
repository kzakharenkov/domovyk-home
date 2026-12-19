# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""2D-прев'ю плати для README (hardware/<плата>/<плата>-pcb-preview.png): верх і зворот (вигляд знизу,
дзеркально) поруч, мідь кіл класу HV — помаранчевим, решта міді — зеленим, площадки — золотим.
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" tools/pcb/board_preview.py <плата.kicad_pcb> <out.png> ["заголовок"]
Класи кіл — з netclass_patterns файлу .kicad_pro поруч із платою (pcbnew без GUI їх не застосовує).
"""
import json
import math
import os
import sys

import pcbnew
from PIL import Image, ImageDraw, ImageFont

P, OUT = sys.argv[1], sys.argv[2]
TITLE = sys.argv[3] if len(sys.argv) > 3 else ""
b = pcbnew.LoadBoard(P)
pro = os.path.splitext(P)[0] + ".kicad_pro"
HV = set()
if os.path.exists(pro):
    pats = json.load(open(pro, encoding="utf-8"))["net_settings"].get("netclass_patterns") or []
    HV = {x["pattern"] for x in pats if x["netclass"] == "HV"}

S = 14            # пікселів на мм
PAD_M = 2         # поле навколо плати, мм
BOARD = (58, 138, 80)
POUR = {False: (30, 107, 58), True: (196, 98, 40)}      # заливки: низьковольтні / 230 В
TRACK = {False: (92, 184, 92), True: (232, 130, 58)}
PADC = {False: (224, 184, 90), True: (240, 160, 80)}
HOLE = (0, 0, 0)
SILK = (255, 255, 255)
F, B = pcbnew.F_Cu, pcbnew.B_Cu

edge = b.GetBoardEdgesBoundingBox()
X0, Y0 = edge.GetLeft() / 1e6 - PAD_M, edge.GetTop() / 1e6 - PAD_M
W = int((edge.GetWidth() / 1e6 + 2 * PAD_M) * S)
H = int((edge.GetHeight() / 1e6 + 2 * PAD_M) * S)
FONT = os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "DejaVuSans.ttf")
if not os.path.exists(FONT):
    FONT = os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "arial.ttf")


def font(px):
    return ImageFont.truetype(FONT, max(8, int(px)))


def side(layer, mirror):
    silk = pcbnew.F_SilkS if layer == F else pcbnew.B_SilkS
    im = Image.new("RGB", (W, H), (255, 255, 255))
    d = ImageDraw.Draw(im)

    def pt(x, y):
        u, v = (x / 1e6 - X0) * S, (y / 1e6 - Y0) * S
        return (W - u if mirror else u, v)

    d.rectangle([pt(edge.GetLeft(), edge.GetTop()), pt(edge.GetRight(), edge.GetBottom())] if not mirror else
                [pt(edge.GetRight(), edge.GetTop()), pt(edge.GetLeft(), edge.GetBottom())],
                fill=BOARD, outline=(200, 200, 200), width=2)

    def poly(ps, col):
        for k in range(ps.OutlineCount()):
            o = ps.Outline(k)
            pts = [pt(o.CPoint(i).x, o.CPoint(i).y) for i in range(o.PointCount())]
            if len(pts) > 2:
                d.polygon(pts, fill=col)
            for h in range(ps.HoleCount(k)):
                hh = ps.Hole(k, h)
                hp = [pt(hh.CPoint(i).x, hh.CPoint(i).y) for i in range(hh.PointCount())]
                if len(hp) > 2:
                    d.polygon(hp, fill=BOARD)

    for z in b.Zones():
        if not z.GetIsRuleArea() and z.IsOnLayer(layer):
            poly(z.GetFilledPolysList(layer), POUR[z.GetNetname() in HV])

    def seg(a, c, w, col):
        r = w / 1e6 * S / 2
        d.line([pt(a.x, a.y), pt(c.x, c.y)], fill=col, width=max(1, int(2 * r)))
        for q in (a, c):
            x, y = pt(q.x, q.y)
            d.ellipse([x - r, y - r, x + r, y + r], fill=col)

    for t in b.GetTracks():
        hv = t.GetNetname() in HV
        if t.GetClass() == "PCB_VIA":
            x, y = pt(t.GetPosition().x, t.GetPosition().y)
            r, rd = t.GetWidth() / 2e6 * S, t.GetDrillValue() / 2e6 * S
            d.ellipse([x - r, y - r, x + r, y + r], fill=TRACK[hv])
            d.ellipse([x - rd, y - rd, x + rd, y + rd], fill=(60, 60, 40))
        elif t.GetLayer() == layer:
            seg(t.GetStart(), t.GetEnd(), t.GetWidth(), TRACK[hv])

    holes = []
    for fp in b.GetFootprints():
        for p in fp.Pads():
            if p.GetDrillSize().x:
                holes.append((p.GetPosition(), max(p.GetDrillSize().x, p.GetDrillSize().y) / 2e6))
            if not p.IsOnLayer(layer):
                continue
            col = PADC[p.GetNetname() in HV]
            c = p.GetPosition()
            sx, sy = p.GetSize().x / 2, p.GetSize().y / 2
            a = math.radians(-p.GetOrientationDegrees())
            sh = p.GetShape()
            if sh == pcbnew.PAD_SHAPE_CIRCLE:
                x, y = pt(c.x, c.y)
                r = sx / 1e6 * S
                d.ellipse([x - r, y - r, x + r, y + r], fill=col)
            elif sh == pcbnew.PAD_SHAPE_OVAL:
                ln, w = (sx - sy, 2 * sy) if sx > sy else (sy - sx, 2 * sx)
                ax, ay = (math.cos(a), math.sin(a)) if sx > sy else (-math.sin(a), math.cos(a))
                seg(pcbnew.VECTOR2I(int(c.x - ax * ln), int(c.y - ay * ln)),
                    pcbnew.VECTOR2I(int(c.x + ax * ln), int(c.y + ay * ln)), w, col)
            else:
                pts = []
                for ux, uy in ((-sx, -sy), (sx, -sy), (sx, sy), (-sx, sy)):
                    pts.append(pt(c.x + ux * math.cos(a) - uy * math.sin(a), c.y + ux * math.sin(a) + uy * math.cos(a)))
                d.polygon(pts, fill=col)
    for c, r in holes:
        x, y = pt(c.x, c.y)
        r *= S
        d.ellipse([x - r, y - r, x + r, y + r], fill=HOLE)

    # шовкографія: лінії посадкових місць і плати, позначення й написи
    def silk_shape(g):
        if g.GetShape() == pcbnew.SHAPE_T_SEGMENT:
            d.line([pt(g.GetStart().x, g.GetStart().y), pt(g.GetEnd().x, g.GetEnd().y)], fill=SILK, width=1)
        elif g.GetShape() == pcbnew.SHAPE_T_RECT:
            s, e = g.GetStart(), g.GetEnd()
            for a1, a2 in (((s.x, s.y), (e.x, s.y)), ((e.x, s.y), (e.x, e.y)), ((e.x, e.y), (s.x, e.y)), ((s.x, e.y), (s.x, s.y))):
                d.line([pt(*a1), pt(*a2)], fill=SILK, width=1)
        elif g.GetShape() == pcbnew.SHAPE_T_CIRCLE:
            x, y = pt(g.GetCenter().x, g.GetCenter().y)
            r = g.GetRadius() / 1e6 * S
            d.ellipse([x - r, y - r, x + r, y + r], outline=SILK, width=1)

    def text(t):
        if not t.IsVisible() or t.GetLayer() != silk:
            return
        x, y = pt(t.GetTextPos().x, t.GetTextPos().y)
        f = font(t.GetTextSize().y / 1e6 * S * 0.9)
        ang = t.GetDrawRotation().AsDegrees() if hasattr(t, "GetDrawRotation") else t.GetTextAngleDegrees()
        lines = t.GetShownText(False).split("\n")
        tw = max(d.textlength(s, font=f) for s in lines)
        th = int(f.size * 1.25) * len(lines)
        tile = Image.new("RGBA", (int(tw) + 4, th + 4), (0, 0, 0, 0))
        td = ImageDraw.Draw(tile)
        for i, s in enumerate(lines):
            td.text(((tw - td.textlength(s, font=f)) / 2 + 2, 2 + i * int(f.size * 1.25)), s, font=f, fill=SILK)
        tile = tile.rotate(ang if not mirror else -ang, expand=True)
        im.paste(tile, (int(x - tile.width / 2), int(y - tile.height / 2)), tile)

    for fp in b.GetFootprints():
        for g in fp.GraphicalItems():
            if g.GetLayer() == silk and g.GetClass() == "PCB_SHAPE":
                silk_shape(g)
        text(fp.Reference())
    for g in b.GetDrawings():
        if g.GetLayer() == silk:
            if g.GetClass() == "PCB_TEXT":
                text(g)
            elif g.GetClass() == "PCB_SHAPE":
                silk_shape(g)
    return im


top, bot = side(F, False), side(B, True)
GAP, HEAD = 50, 90 if TITLE else 50
out = Image.new("RGB", (2 * W + GAP, H + HEAD), (255, 255, 255))
out.paste(top, (0, HEAD))
out.paste(bot, (W + GAP, HEAD))
d = ImageDraw.Draw(out)
f1, f2 = font(26), font(24)
if TITLE:
    d.text(((out.width - d.textlength(TITLE, font=f1)) / 2, 8), TITLE, font=f1, fill=(0, 0, 0))
for s, x0 in (("Верх", 0), ("Зворот (вигляд знизу)", W + GAP)):
    d.text((x0 + (W - d.textlength(s, font=f2)) / 2, HEAD - 38), s, font=f2, fill=(0, 0, 0))
out.save(OUT, optimize=True)
print(OUT, out.size)
