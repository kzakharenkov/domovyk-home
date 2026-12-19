# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Перехідний GND біля кожної SMD-площадки GND (профіль cnc) — до трасування.
#   python.exe gnd_fanout.py <in.kicad_pcb> <out.kicad_pcb>
# На фрезерованій двошаровій платі SMD-площадки GND легко опиняються в острівці заливки, закритому
# доріжками з обох боків, і другий прохід Freerouting їх не доводить. Короткий відвід до перехідного
# виводить кожну таку площадку на заливку нижнього шару; Freerouting потім обходить його як перешкоду.
import math
import os
import sys

import pcbnew

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pcb_profile as prof  # noqa: E402

SRC, OUT = sys.argv[1:3]
PRF = prof.get()
mm = pcbnew.FromMM
tomm = pcbnew.ToMM
b = pcbnew.LoadBoard(SRC)
gnd = b.FindNet('GND')
VIA_W = PRF['via_d'] / 1000.0 if PRF['via_d'] else 0.6
VIA_DRILL = 0.9 if PRF['via_d'] else 0.3
CLR = PRF['clr'] / 1000.0
edge = b.GetBoardEdgesBoundingBox()
others = [(p, p.GetPosition()) for fp in b.GetFootprints() for p in fp.Pads()]
placed = []
# PCB_GND_FANOUT_PADS="U1.2,U3.9" — лише ці площадки (заводська плата: точкове виведення ніжок,
# до яких заливка не дістає); інакше — усі SMD-площадки GND (cnc)
ONLY = {x.strip() for x in os.environ.get('PCB_GND_FANOUT_PADS', '').split(',') if x.strip()}


def pad_id(q):
    # SWIG щоразу дає нову обгортку, тож «is» ту саму площадку не впізнає
    return (q.GetParentFootprint().GetReference(), q.GetNumber())


def seg_clear(p, x, y, w, layer):
    """Відвід від площадки p до (x, y) шириною w на шарі layer не зачіпає чужих площадок цього шару."""
    px, py = tomm(p.GetPosition().x), tomm(p.GetPosition().y)
    own = pad_id(p)
    for i in range(1, 11):
        pt = pcbnew.VECTOR2I(mm(px + (x - px) * i / 10), mm(py + (y - py) * i / 10))
        for q, _ in others:
            if q.IsOnLayer(layer) and pad_id(q) != own and q.HitTest(pt, mm(w / 2 + CLR)):
                return False
    return True


def clear_at(x, y, own):
    """Немає чужих площадок і вже поставлених перехідних ближче за отвір + зазор."""
    pt = pcbnew.VECTOR2I(mm(x), mm(y))
    acc = mm(VIA_W / 2 + CLR)
    for p, _ in others:
        if pad_id(p) == pad_id(own):
            continue
        if p.HitTest(pt, acc):
            return False
    if any((x - vx) ** 2 + (y - vy) ** 2 < (VIA_W + CLR) ** 2 for vx, vy in placed):
        return False
    m = VIA_W / 2 + 0.8
    return (tomm(edge.GetLeft()) + m < x < tomm(edge.GetRight()) - m
            and tomm(edge.GetTop()) + m < y < tomm(edge.GetBottom()) - m)


n = 0
for fp in b.GetFootprints():
    for p in fp.Pads():
        if p.GetNetname() != 'GND' or p.GetAttribute() != pcbnew.PAD_ATTRIB_SMD:
            continue
        if ONLY and '%s.%s' % (fp.GetReference(), p.GetNumber()) not in ONLY:
            continue
        # відвід вужчий за площадку: між сусідніми ніжками дрібного кроку (VSSOP 0,5 мм) лишається зазор
        tw = min(0.6, 0.8 * min(tomm(p.GetSize().x), tomm(p.GetSize().y))) if ONLY else None
        lay = pcbnew.F_Cu if p.IsOnLayer(pcbnew.F_Cu) else pcbnew.B_Cu
        px, py = tomm(p.GetPosition().x), tomm(p.GetPosition().y)
        half = max(tomm(p.GetSize().x), tomm(p.GetSize().y)) / 2
        best = None
        for step in (0.0, 0.5, 1.0, 1.5, 2.0):
            for k in range(16):
                a = 2 * math.pi * k / 16
                d = half + VIA_W / 2 + CLR + step
                x, y = px + d * math.cos(a), py + d * math.sin(a)
                if clear_at(x, y, p) and (tw is None or seg_clear(p, x, y, tw, lay)):
                    best = (x, y)
                    break
            if best:
                break
        if not best:
            print('немає місця для перехідного біля %s.%s' % (fp.GetReference(), p.GetNumber()))
            continue
        v = pcbnew.PCB_VIA(b)
        v.SetPosition(pcbnew.VECTOR2I(mm(best[0]), mm(best[1])))
        v.SetWidth(mm(VIA_W))
        v.SetDrill(mm(VIA_DRILL))
        v.SetNet(gnd)
        b.Add(v)
        t = pcbnew.PCB_TRACK(b)
        t.SetStart(p.GetPosition())
        t.SetEnd(v.GetPosition())
        t.SetWidth(mm(tw if tw else min(0.6, half * 2)))
        t.SetLayer(pcbnew.F_Cu if p.IsOnLayer(pcbnew.F_Cu) else pcbnew.B_Cu)
        t.SetNet(gnd)
        b.Add(t)
        placed.append(best)
        n += 1
b.Save(OUT)
print('перехідних біля SMD GND:', n)
