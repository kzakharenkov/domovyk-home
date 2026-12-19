# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Посунути позначення, що лежать на перехідних (див. silk_via_check.py): найближча вільна позиція —
без перехідних (запас 0,1 мм), чужої шовкографії й площадок (0,15 мм), у межах плати (0,5 мм).
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" tools/pcb/silk_via_fix.py <плата.kicad_pcb> R9,C9,...
Список — позначення з виводу silk_via_check.py. Плата перезаписується; після — DRC і silk_via_check."""
import math
import sys

import pcbnew

P = sys.argv[1]
REFS = sys.argv[2].split(",")
mm = pcbnew.FromMM
tomm = pcbnew.ToMM
b = pcbnew.LoadBoard(P)
SILK = (pcbnew.F_SilkS, pcbnew.B_SilkS)
vias = [t for t in b.GetTracks() if t.GetClass() == "PCB_VIA"]
edge = b.GetBoardEdgesBoundingBox()


def silk_shapes(skip):
    out = []
    for fp in b.GetFootprints():
        for t in [fp.Reference(), fp.Value()]:
            if t is not skip and t.GetLayer() in SILK and t.IsVisible():
                out.append((t.GetLayer(), t.GetEffectiveTextShape()))
        for g in fp.GraphicalItems():
            if g is skip or g.GetLayer() not in SILK:
                continue
            sh = g.GetEffectiveTextShape() if g.GetClass() == "PCB_TEXT" else g.GetEffectiveShape()
            out.append((g.GetLayer(), sh))
    return out


def ok(t):
    lay = t.GetLayer()
    cu = pcbnew.F_Cu if lay == pcbnew.F_SilkS else pcbnew.B_Cu
    sh = t.GetEffectiveTextShape()
    bb = t.GetBoundingBox()
    if (bb.GetLeft() < edge.GetLeft() + mm(0.5) or bb.GetRight() > edge.GetRight() - mm(0.5)
            or bb.GetTop() < edge.GetTop() + mm(0.5) or bb.GetBottom() > edge.GetBottom() - mm(0.5)):
        return False
    for v in vias:
        c = v.GetPosition()
        if sh.Collide(pcbnew.SEG(c, c), int(v.GetWidth() / 2 + mm(0.1))):
            return False
    for fp in b.GetFootprints():
        for p in fp.Pads():
            if p.IsOnLayer(cu) and p.GetBoundingBox().Intersects(bb.Inflate(mm(0.3))):
                if sh.Collide(p.GetEffectiveShape(cu), mm(0.15)):
                    return False
    for l, o in SHAPES:
        if l == lay and o.BBox().Intersects(bb.Inflate(mm(0.3))) and sh.Collide(o, mm(0.15)):
            return False
    return True


for ref in REFS:
    fp = [f for f in b.GetFootprints() if f.GetReference() == ref][0]
    t = fp.Reference()
    SHAPES = silk_shapes(t)
    p0 = t.GetPosition()
    a0 = t.GetTextAngleDegrees()
    best = None
    for r in [x * 0.1 for x in range(0, 41)]:
        for k in range(24 if r else 1):
            a = 2 * math.pi * k / 24
            for ang in (a0, (a0 + 90) % 180):
                t.SetPosition(pcbnew.VECTOR2I(p0.x + mm(r * math.cos(a)), p0.y + mm(r * math.sin(a))))
                t.SetTextAngleDegrees(ang)
                if ok(t):
                    best = (t.GetPosition(), ang, r)
                    break
            if best:
                break
        if best:
            break
    if best:
        t.SetPosition(best[0])
        t.SetTextAngleDegrees(best[1])
        print("%s: зсув %.1f мм, кут %g" % (ref, best[2], best[1]))
    else:
        t.SetPosition(p0)
        t.SetTextAngleDegrees(a0)
        print("%s: місця не знайдено" % ref)
b.Save(P)
