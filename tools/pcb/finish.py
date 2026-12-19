# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Імпорт SES, заливки GND, заповнення зон.
# python.exe finish.py <in.kicad_pcb> <route.ses | -> <out.kicad_pcb>
# Профіль — PCB_PROFILE (pcb_profile.py):
#  - fab: заливка GND на обох шарах і рідкі зшивальні перехідні отвори (крок 10 мм);
#  - cnc: заливка на обох шарах без зшивальних отворів — шари з'єднують THT-пади GND;
#  - single: заливка лише на B.Cu; кожен шматок верхнього шару разом із його «перехідними» стає
#    дротяною перемичкою W1, W2… (отвори ⌀0,9 з площадками лише знизу, дріт — на F.SilkS).
# Правила (ширини, зазори) плата бере з власних налаштувань і .kicad_dru — тут їх не змінюємо.
import math
import os
import sys

import pcbnew

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pcb_profile as prof  # noqa: E402

SRC, SES, OUT = sys.argv[1:4]
PRF = prof.get()
SINGLE = PRF['single']
mm = pcbnew.FromMM
tomm = pcbnew.ToMM
b = pcbnew.LoadBoard(SRC)
if SES != '-':
    print('SES', pcbnew.ImportSpecctraSES(b, SES))
if os.environ.get('PCB_RESTORE_HV_FROM'):        # доріжки 230 В — як у вхідній платі (restore_hv.py)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import restore_hv
    _hv_src = restore_hv.restore(os.environ['PCB_RESTORE_HV_FROM'], b)
F, B = pcbnew.F_Cu, pcbnew.B_Cu


# ---------------------------------------------------------------- дротяні перемички (одношарова)
def make_jumpers():
    tracks = [t for t in b.GetTracks() if t.GetClass() != 'PCB_VIA' and t.GetLayer() == F]
    vias = [t for t in b.GetTracks() if t.GetClass() == 'PCB_VIA']
    key = lambda p: (round(tomm(p.x), 3), round(tomm(p.y), 3))
    parent = {}

    def find(a):
        while parent.setdefault(a, a) != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for t in tracks:
        parent[find(key(t.GetStart()))] = find(key(t.GetEnd()))
    groups = {}
    for v in vias:
        k = key(v.GetPosition())
        if k in parent:
            groups.setdefault(find(k), []).append(v)
    n = 0
    for vs in groups.values():
        if len(vs) < 2:
            print('УВАГА: верхній відрізок лише з одним отвором', key(vs[0].GetPosition()))
            continue
        # ланцюжок «найближчий сусід» — дріт між кожною парою сусідніх отворів
        chain, rest = [vs[0]], vs[1:]
        while rest:
            last = chain[-1].GetPosition()
            nxt = min(rest, key=lambda v: (v.GetPosition() - last).EuclideanNorm())
            rest.remove(nxt)
            chain.append(nxt)
        for a, c in zip(chain, chain[1:]):
            n += 1
            pa, pc = a.GetPosition(), c.GetPosition()
            fp = pcbnew.FOOTPRINT(b)
            fp.SetReference('W%d' % n)
            fp.SetValue('Wire')
            fp.SetBoardOnly(True)
            fp.SetExcludedFromBOM(True)
            fp.SetPosition(pcbnew.VECTOR2I((pa.x + pc.x) // 2, (pa.y + pc.y) // 2))
            b.Add(fp)
            for num, p in (('1', pa), ('2', pc)):
                pad = pcbnew.PAD(fp)
                pad.SetNumber(num)
                pad.SetAttribute(pcbnew.PAD_ATTRIB_PTH)
                pad.SetShape(pcbnew.PAD_SHAPE_CIRCLE)
                pad.SetSize(pcbnew.VECTOR2I(mm(2.0), mm(2.0)))
                pad.SetDrillSize(pcbnew.VECTOR2I(mm(0.9), mm(0.9)))
                ls = pcbnew.LSET()
                ls.AddLayer(B)
                ls.AddLayer(pcbnew.B_Mask)
                pad.SetLayerSet(ls)
                pad.SetNet(a.GetNet())
                fp.Add(pad)
                pad.SetPosition(p)
            line = pcbnew.PCB_SHAPE(fp)
            line.SetShape(pcbnew.SHAPE_T_SEGMENT)
            line.SetStart(pa)
            line.SetEnd(pc)
            line.SetLayer(pcbnew.F_SilkS)
            line.SetWidth(mm(0.4))
            fp.Add(line)
            ref = fp.Reference()
            ref.SetLayer(pcbnew.F_Fab)
            ref.SetPosition(fp.GetPosition())
            fp.Value().SetVisible(False)
    # Delete, а не Remove: після Remove обгортки pcbnew ламаються — b.Footprints(), z.Outline() повертають
    # голий SwigPyObject (2026-12-06, перехідник adapter-s3, 15 перемичок)
    for t in tracks + vias:
        b.Delete(t)
    print('дротяних перемичок:', n)


# ---------------------------------------------------------------- контур плати — з Edge.Cuts
segs = [d for d in b.GetDrawings() if d.GetLayer() == pcbnew.Edge_Cuts]
rects = [d for d in segs if d.GetShape() == pcbnew.SHAPE_T_RECT]
segs = [d for d in segs if d.GetShape() != pcbnew.SHAPE_T_RECT]
if rects and not segs:   # край — один прямокутник (вузол-реле): кути, а не ланцюжок відрізків (інакше заливка з
    # однієї точки); коли контур — відрізки, прямокутники — це внутрішні прорізи (плата 230 В, controller-s3)
    s0, e0 = rects[0].GetStart(), rects[0].GetEnd()
    pts = [pcbnew.VECTOR2I(s0.x, s0.y), pcbnew.VECTOR2I(e0.x, s0.y), pcbnew.VECTOR2I(e0.x, e0.y),
           pcbnew.VECTOR2I(s0.x, e0.y)]
    segs = []
else:
    pts = [segs[0].GetStart()]
left = segs[1:] if segs else []
cur = segs[0] if segs else None
pt = cur.GetEnd() if cur else None
while left:
    nxt = next(s for s in left if s.GetStart() == pt or s.GetEnd() == pt)
    left.remove(nxt)
    pts.append(pt)
    pt = nxt.GetEnd() if nxt.GetStart() == pt else nxt.GetStart()

if SINGLE:
    make_jumpers()      # після читання контуру: нові посадкові місця ламають ітератор креслень

# під антеною модуля ESP32 заливки немає на всю ширину плати DevKit (траси там лишаються дозволені —
# зона заборони трас у посадковому місці вужча, по ширині самої антени)
ANT_PAD_X = float(os.environ.get('PCB_ANT_POUR_PAD', '0'))   # мм; 0 — зона антени вже на всю ширину
for fp in (list(b.GetFootprints()) if ANT_PAD_X > 0 else []):
    for az in fp.Zones():
        if not az.GetIsRuleArea() or 'antenna' not in az.GetZoneName():
            continue
        bb = az.GetBoundingBox()
        ko = pcbnew.ZONE(b)
        ko.SetIsRuleArea(True)
        ko.SetDoNotAllowCopperPour(True)
        ko.SetDoNotAllowTracks(False)
        ko.SetDoNotAllowVias(False)
        ko.SetDoNotAllowPads(False)
        ko.SetDoNotAllowFootprints(False)
        ls = pcbnew.LSET()
        ls.AddLayer(F)
        ls.AddLayer(B)
        ko.SetLayerSet(ls)
        o = ko.Outline()
        o.NewOutline()
        for x, y in ((bb.GetLeft() - mm(ANT_PAD_X), bb.GetTop()), (bb.GetRight() + mm(ANT_PAD_X), bb.GetTop()),
                     (bb.GetRight() + mm(ANT_PAD_X), bb.GetBottom()), (bb.GetLeft() - mm(ANT_PAD_X), bb.GetBottom())):
            o.Append(x, y)
        b.Add(ko)

gnd = b.FindNet('GND')
zones = {}
for layer in ((B,) if SINGLE else (F, B)):
    z = pcbnew.ZONE(b)
    z.SetLayer(layer)
    z.SetNet(gnd)
    z.SetZoneName('GND')
    z.SetAssignedPriority(0)
    z.SetMinThickness(mm(PRF['pour_min']))     # під фрезу — без тонких перешийків
    z.SetLocalClearance(mm(PRF['pour_clr']))
    z.SetPadConnection(pcbnew.ZONE_CONNECTION_THERMAL)
    z.SetThermalReliefGap(mm(0.4))
    z.SetThermalReliefSpokeWidth(mm(0.5))
    z.SetIslandRemovalMode(pcbnew.ISLAND_REMOVAL_MODE_ALWAYS)
    o = z.Outline()
    o.NewOutline()
    for p in pts:
        o.Append(p.x, p.y)
    b.Add(z)
    zones[layer] = z
# GND-пади — суцільне з'єднання із заливкою: термобар'єри біля країв і щільних трас Freerouting
# залишає з однією спицею (DRC starved_thermal), а випадковий результат трасування щоразу інший
for fp in b.GetFootprints():
    for p in fp.Pads():
        if p.GetNetname() == 'GND':
            p.SetZoneConnection(pcbnew.ZONE_CONNECTION_FULL)
if os.environ.get('PCB_RESTORE_HV_FROM'):        # заливки GND — далі зазору HV від міді 230 В (restore_hv.py)
    restore_hv.cut_gnd(os.environ['PCB_RESTORE_HV_FROM'], b, list(zones.values()))
filler = pcbnew.ZONE_FILLER(b)
filler.Fill(b.Zones())

if SINGLE:
    b.Save(OUT)
    print('saved', OUT, '(одношарова)')
    sys.exit(0)

# ---------------------------------------------------------------- перехідні GND: місця й перевірки
VIA_W, VIA_DRILL = (PRF['via_d'] / 1000.0, 0.9) if PRF['via_d'] else (0.6, 0.3)
HOLES = [(tomm(fp.GetPosition().x), tomm(fp.GetPosition().y)) for fp in b.GetFootprints()
         if fp.GetReference().startswith('H')]
RULE = []   # зони-заборони антени (у посадковому місці DevKit) — там отворів не ставимо
for fp in b.GetFootprints():
    for z in fp.Zones():
        if not z.GetIsRuleArea() or 'antenna' not in z.GetZoneName():
            continue
        bb = z.GetBoundingBox()
        RULE.append((tomm(bb.GetLeft()), tomm(bb.GetTop()), tomm(bb.GetRight()), tomm(bb.GetBottom())))
PAD_BOXES = []
for fp in b.GetFootprints():
    for p in fp.Pads():
        bb = p.GetBoundingBox()
        th = p.GetAttribute() in (pcbnew.PAD_ATTRIB_PTH, pcbnew.PAD_ATTRIB_NPTH)
        m = (0.8 if th else 0.5) + VIA_W / 2 - 0.3
        PAD_BOXES.append((tomm(bb.GetLeft()) - m, tomm(bb.GetTop()) - m, tomm(bb.GetRight()) + m, tomm(bb.GetBottom()) + m))
VIAS = [(tomm(t.GetPosition().x), tomm(t.GetPosition().y)) for t in b.GetTracks() if t.GetClass() == 'PCB_VIA']
R_TEST = VIA_W / 2 + 0.05    # отвір усередині острівця (край острівця вже на зазорі від чужих мереж)


def ring_in(polys, x, y, sub=-1):
    for k in range(13):
        a = 2 * math.pi * k / 12
        r = 0 if k == 12 else R_TEST
        if not polys.Contains(pcbnew.VECTOR2I(mm(x + r * math.cos(a)), mm(y + r * math.sin(a))), sub):
            return False
    return True


def spot_free(x, y, extra):
    if any((x - hx) ** 2 + (y - hy) ** 2 < 4.2 ** 2 for hx, hy in HOLES):
        return False
    if any(l - 0.8 <= x <= r + 0.8 and t - 0.8 <= y <= bt + 0.8 for l, t, r, bt in RULE):
        return False
    if any(l <= x <= r and t <= y <= bt for l, t, r, bt in PAD_BOXES):
        return False
    gap = VIA_W + 0.7
    return not any((x - sx) ** 2 + (y - sy) ** 2 < gap ** 2 for sx, sy in extra + VIAS)


def add_via(x, y):
    v = pcbnew.PCB_VIA(b)
    v.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
    v.SetWidth(mm(VIA_W))
    v.SetDrill(mm(VIA_DRILL))
    v.SetNet(gnd)
    b.Add(v)


added = []

# ---------------------------------------------------------------- рідке зшивання сіткою (fab)
if PRF['stitch'] > 0:
    STEP = PRF['stitch']
    bb = b.GetBoardEdgesBoundingBox()
    y = tomm(bb.GetTop()) + 3.0
    while y < tomm(bb.GetBottom()) - 1.5:
        x = tomm(bb.GetLeft()) + 3.0
        while x < tomm(bb.GetRight()) - 1.5:
            if (spot_free(x, y, added) and ring_in(zones[F].GetFilledPolysList(F), x, y)
                    and ring_in(zones[B].GetFilledPolysList(B), x, y)):
                add_via(x, y)
                added.append((x, y))
            x += STEP
        y += STEP
    print('зшивальних отворів (сітка %.0f мм): %d' % (STEP, len(added)))
    filler.Fill(b.Zones())


# ---------------------------------------------------------------- адресне зшивання острівців GND
def gnd_components():
    """Компоненти зв'язності землі: острівці заливок обох шарів, площадки, доріжки, перехідні."""
    parent = {}

    def find(a):
        while parent.setdefault(a, a) != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    def union(a, c):
        parent[find(a)] = find(c)

    polys = {L: zones[L].GetFilledPolysList(L) for L in (F, B)}

    def islands_at(pos, layers):
        out = []
        for L in layers:
            for k in range(polys[L].OutlineCount()):
                if polys[L].Contains(pos, k):
                    out.append(('Z', L, k))
        return out

    pads = []
    for fp in b.GetFootprints():
        for p in fp.Pads():
            if p.GetNetname() != 'GND':
                continue
            node = ('P', fp.GetReference(), p.GetNumber())
            parent.setdefault(node, node)
            pads.append((node, p))
            lays = [L for L in (F, B) if p.IsOnLayer(L)]
            for isl in islands_at(p.GetPosition(), lays):
                union(node, isl)
    ends = {}
    for t in b.GetTracks():
        if t.GetNetname() != 'GND':
            continue
        if t.GetClass() == 'PCB_VIA':
            node = ('V', t.GetPosition().x, t.GetPosition().y)
            parent.setdefault(node, node)
            for isl in islands_at(t.GetPosition(), (F, B)):
                union(node, isl)
            ends.setdefault((t.GetPosition().x, t.GetPosition().y), []).append(node)
            continue
        node = ('T', id(t))
        parent.setdefault(node, node)
        for e in (t.GetStart(), t.GetEnd()):
            for isl in islands_at(e, (t.GetLayer(),)):
                union(node, isl)
            ends.setdefault((e.x, e.y), []).append(node)
            for pn, p in pads:
                if p.HitTest(e):
                    union(node, pn)
    for nodes in ends.values():
        for n in nodes[1:]:
            union(nodes[0], n)
    # дротяна перемичка WG з'єднує свої площадки
    for fp in b.GetFootprints():
        if fp.GetReference().startswith('WG'):
            nodes = [('P', fp.GetReference(), p.GetNumber()) for p in fp.Pads()]
            for n in nodes[1:]:
                union(nodes[0], n)
    comps = {}
    for n in list(parent):
        comps.setdefault(find(n), []).append(n)
    return list(comps.values()), polys


for _round in range(30):
    comps, polys = gnd_components()
    comps = [c for c in comps if any(n[0] in ('P', 'Z') for n in c)]
    if len(comps) <= 1:
        break
    main = max(comps, key=lambda c: sum(1 for n in c if n[0] == 'P'))
    main_isl = {(n[1], n[2]) for n in main if n[0] == 'Z'}
    fixed = False
    for comp in sorted(comps, key=len):
        if comp is main:
            continue
        for n in comp:
            if n[0] != 'Z':
                continue
            L, k = n[1], n[2]
            other = B if L == F else F
            bb = polys[L].Outline(k).BBox()
            y = tomm(bb.GetTop()) + 0.5
            spot = None
            while y < tomm(bb.GetBottom()) and not spot:
                x = tomm(bb.GetLeft()) + 0.5
                while x < tomm(bb.GetRight()):
                    if spot_free(x, y, added) and ring_in(polys[L], x, y, k):
                        for (ML, mk) in main_isl:
                            if ML == other and ring_in(polys[other], x, y, mk):
                                spot = (x, y)
                                break
                    if spot:
                        break
                    x += 0.5
                y += 0.5
            if spot:
                add_via(*spot)
                added.append(spot)
                fixed = True
                break
        if fixed:
            break
    if not fixed:
        break
    filler.Fill(b.Zones())
print('перехідних GND усього додано: %d' % len(added))


# ---------------------------------------------------------------- дротяні перемички GND
# Острівець, закритий доріжками на обох шарах, перехідним не з'єднати — тоді дріт зі сторони
# компонентів між отвором в острівці й найближчим отвором в основній землі. Отвори — лише там, де на
# обох шарах GND (жодної чужої міді біля отвору).
def any_gnd_ring(x, y):
    return ring_in(polys[F], x, y) and ring_in(polys[B], x, y)


def add_wire(n, pa, pc):
    """pa/pc = (x, y, шар | None) або (x, y, 'SMD', шар); None — отвір із площадкою на обох шарах,
    'SMD' — без отвору: дріт паяється на наявну SMD-площадку GND."""
    fp = pcbnew.FOOTPRINT(b)
    fp.SetReference('WG%d' % n)
    fp.SetValue('Wire GND')
    fp.SetBoardOnly(True)
    fp.SetExcludedFromBOM(True)
    ends = [(pa[2], pa[3] if len(pa) > 3 else None), (pc[2], pc[3] if len(pc) > 3 else None)]
    pa = pcbnew.VECTOR2I(mm(pa[0]), mm(pa[1]))
    pc = pcbnew.VECTOR2I(mm(pc[0]), mm(pc[1]))
    fp.SetPosition(pcbnew.VECTOR2I((pa.x + pc.x) // 2, (pa.y + pc.y) // 2))
    b.Add(fp)
    for num, p, (lay, smd_lay) in (('1', pa, ends[0]), ('2', pc, ends[1])):
        pad = pcbnew.PAD(fp)
        pad.SetNumber(num)
        if lay == 'SMD':
            pad.SetAttribute(pcbnew.PAD_ATTRIB_SMD)
            pad.SetShape(pcbnew.PAD_SHAPE_CIRCLE)
            pad.SetSize(pcbnew.VECTOR2I(mm(0.8), mm(0.8)))
            ls = pcbnew.LSET()
            ls.AddLayer(smd_lay)
            pad.SetLayerSet(ls)
            pad.SetNet(gnd)
            fp.Add(pad)
            pad.SetPosition(p)
            continue
        pad.SetAttribute(pcbnew.PAD_ATTRIB_PTH)
        pad.SetShape(pcbnew.PAD_SHAPE_CIRCLE)
        pad.SetSize(pcbnew.VECTOR2I(mm(VIA_W), mm(VIA_W)))
        pad.SetDrillSize(pcbnew.VECTOR2I(mm(VIA_DRILL), mm(VIA_DRILL)))
        if lay is None:
            pad.SetLayerSet(pcbnew.PAD.PTHMask())
        else:
            ls = pcbnew.LSET()
            ls.AddLayer(lay)
            ls.AddLayer(pcbnew.F_Mask if lay == F else pcbnew.B_Mask)
            pad.SetLayerSet(ls)
        pad.SetNet(gnd)
        pad.SetZoneConnection(pcbnew.ZONE_CONNECTION_FULL)
        fp.Add(pad)
        pad.SetPosition(p)
    line = pcbnew.PCB_SHAPE(fp)
    line.SetShape(pcbnew.SHAPE_T_SEGMENT)
    line.SetStart(pa)
    line.SetEnd(pc)
    line.SetLayer(pcbnew.F_SilkS)
    line.SetWidth(mm(0.4))
    fp.Add(line)
    fp.Reference().SetLayer(pcbnew.F_Fab)
    fp.Value().SetVisible(False)


FOREIGN = [it for it in list(b.GetTracks()) if it.GetNetname() != 'GND']
FOREIGN_PADS = [p for fp in b.GetFootprints() for p in fp.Pads() if p.GetNetname() != 'GND']


def hole_clear(x, y, layer):
    """На шарі layer біля отвору немає чужої міді (отвір + зазор 0,4 мм)."""
    pt = pcbnew.VECTOR2I(mm(x), mm(y))
    acc = mm(VIA_W / 2 + 0.4)
    for t in FOREIGN:
        if (t.GetClass() == 'PCB_VIA' or t.GetLayer() == layer) and t.HitTest(pt, acc):
            return False
    for p in FOREIGN_PADS:
        if p.IsOnLayer(layer) and p.HitTest(pt, acc):
            return False
    return True


wires = 0
skip = set()
for _round in range(12):
    comps, polys = gnd_components()
    comps = [c for c in comps if any(n[0] in ('P', 'Z') for n in c)]
    main = max(comps, key=lambda c: sum(1 for n in c if n[0] == 'P'))
    rest = [c for c in comps if c is not main and tuple(sorted(n[1] for n in c if n[0] == 'P')) not in skip]
    if not rest:
        break
    main_isl = [(n[1], n[2]) for n in main if n[0] == 'Z']
    lone = min(rest, key=len)
    lone_isl = [(n[1], n[2]) for n in lone if n[0] == 'Z']
    cand_lone, cand_main = [], []
    # кінець в острівці: мідь острівця навколо отвору, на іншому шарі — земля або порожньо
    for L, k in lone_isl:
        bb = polys[L].Outline(k).BBox()
        other = B if L == F else F
        y = tomm(bb.GetTop()) + 0.25
        while y < tomm(bb.GetBottom()):
            x = tomm(bb.GetLeft()) + 0.25
            while x < tomm(bb.GetRight()):
                if spot_free(x, y, added) and ring_in(polys[L], x, y, k):
                    if ring_in(polys[other], x, y):
                        cand_lone.append((x, y, None))
                    elif hole_clear(x, y, other):
                        cand_lone.append((x, y, L))
                x += 0.25
            y += 0.25
    # кінець в основній землі: земля на обох шарах
    bb = b.GetBoardEdgesBoundingBox()
    y = tomm(bb.GetTop()) + 1.0
    while y < tomm(bb.GetBottom()) - 1.0 and cand_lone:
        x = tomm(bb.GetLeft()) + 1.0
        while x < tomm(bb.GetRight()) - 1.0:
            if spot_free(x, y, added) and any_gnd_ring(x, y):
                pt = pcbnew.VECTOR2I(mm(x), mm(y))
                if any(polys[L].Contains(pt, k) for L, k in main_isl):
                    cand_main.append((x, y, None))
            x += 0.5
        y += 0.5
    if not cand_lone or not cand_main:
        names = tuple(sorted(n[1] for n in lone if n[0] == 'P'))
        print("УВАГА: острівець GND %s не з'єднати навіть перемичкою" % list(names))
        skip.add(names)
        continue
    pa, pc = min(((a, c) for a in cand_lone for c in cand_main),
                 key=lambda ac: (ac[0][0] - ac[1][0]) ** 2 + (ac[0][1] - ac[1][1]) ** 2)
    wires += 1
    add_wire(wires, pa, pc)
    added += [pa[:2], pc[:2]]
    filler.Fill(b.Zones())
print('дротяних перемичок GND: %d' % wires)
b.Save(OUT)
print('saved', OUT)
