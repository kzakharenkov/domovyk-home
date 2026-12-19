# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Вивантаження фрезерованої плати для генератора G-коду (cnc_gcode.py).
# "C:/Program Files/KiCad/8.0/bin/python.exe" cnc_export.py <board.kicad_pcb> <out.json>
# Мідь кожного шару — полігони в мм (з перезаливкою зон), отвори (центр, ⌀) і контур Edge.Cuts.
import json
import sys

import pcbnew

SRC, OUT = sys.argv[1:3]
b = pcbnew.LoadBoard(SRC)
tomm = pcbnew.ToMM

# зони — свіжа заливка, щоб мідь точно відповідала доріжкам
pcbnew.ZONE_FILLER(b).Fill(b.Zones())


def polys(layer):
    ps = pcbnew.SHAPE_POLY_SET()
    b.ConvertBrdLayerToPolygonalContours(layer, ps)
    ps.Simplify(pcbnew.SHAPE_POLY_SET.PM_FAST)
    out = []
    for i in range(ps.OutlineCount()):
        rings = [ps.Outline(i)] + [ps.Hole(i, h) for h in range(ps.HoleCount(i))]
        out.append([[[tomm(r.CPoint(k).x), tomm(r.CPoint(k).y)] for k in range(r.PointCount())]
                    for r in rings])
    return out


holes = []
for fp in b.GetFootprints():
    for p in fp.Pads():
        d = p.GetDrillSize()
        if d.x <= 0:
            continue
        c = p.GetPosition()
        # паз: довжина й кут осі (KiCad: кут проти годинникової при осі Y донизу)
        ang = p.GetOrientation().AsDegrees() + (90 if d.y > d.x else 0)
        holes.append({'x': tomm(c.x), 'y': tomm(c.y), 'd': round(tomm(min(d.x, d.y)), 3),
                      'slot': d.x != d.y, 'len': round(tomm(max(d.x, d.y)), 3), 'ang': ang,
                      'ref': fp.GetReference()})
for t in b.GetTracks():
    if t.GetClass() == 'PCB_VIA':
        c = t.GetPosition()
        holes.append({'x': tomm(c.x), 'y': tomm(c.y), 'd': round(tomm(t.GetDrillValue()), 3),
                      'slot': False, 'ref': 'via'})

edge = pcbnew.SHAPE_POLY_SET()
b.GetBoardPolygonOutlines(edge)
ring = edge.Outline(0)
outline = [[tomm(ring.CPoint(k).x), tomm(ring.CPoint(k).y)] for k in range(ring.PointCount())]

# гравіювання: штрихи текстів шару User.1 (підписи виводів) — відрізки по осі штриха
engrave = []
for dr in b.GetDrawings():
    if dr.GetClass() != 'PCB_TEXT' or dr.GetLayer() != pcbnew.User_1:
        continue
    sh = dr.GetEffectiveTextShape()   # тримати посилання: інакше підформи звільняються
    subs = sh.GetSubshapes()
    for i in range(len(subs)):
        c = subs[i].Cast()
        if hasattr(c, 'GetSeg'):
            g = c.GetSeg()
            engrave.append([[tomm(g.A.x), tomm(g.A.y)], [tomm(g.B.x), tomm(g.B.y)]])

json.dump({'F': polys(pcbnew.F_Cu), 'B': polys(pcbnew.B_Cu), 'holes': holes, 'edge': outline,
           'engrave': engrave}, open(OUT, 'w'))
print('F', len(polys(pcbnew.F_Cu)), 'B', len(polys(pcbnew.B_Cu)), 'holes', len(holes),
      'edge', len(outline), 'engrave', len(engrave))
