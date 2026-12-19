# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Генерує плату контролера на ESP32-S3 hardware/controller-s3/controller-s3.kicad_pcb (KiCad 8), для виробника.

Запуск (Python із KiCad):
    python hardware/gen_controller_s3_sch.py
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" hardware/gen_controller_s3_pcb.py
    PCB_PROFILE=fab PCB_DSN_HOOK=$(pwd -W)/tools/pcb/dsn_hv_fix.py PCB_HV_CLR=6200 PCB_GND_FIRST=1 \\
        bash tools/pcb/route.sh hardware/controller-s3/controller-s3.kicad_pcb <вихід.kicad_pcb> 60

Рішення 2026-12-13 (docs/PROJECT-STATE.md §3): корпус D150A, контур і отвори — як у hardware/controller;
ESP32-S3-DevKitC-1 у гніздах; торець 1 (верх, Y = 100) — мережевий: клемник детекторів 230 В (RCD L3 L2 L1 N),
клемник реле (NC COM NO), за 6 мм — I2C (J4); торець 2 (низ) — 5 В, RS-485, DS18B20, USB DevKitC-1 над ними,
GPIO (J5), динамік (J7), світлодіоди. Роз'єми торців виступають за край на 3 мм (до торцевої панелі).

Ізоляція: мідь 230 В (клас HV) — не ближче 6 мм до низьковольтної; виняток — коло котушки реле (клас FIX), не
ближче 3 мм до контактів (як у самому реле, 3,6 мм між його виводами). Усю мідь HV і FIX генератор розводить сам
(доріжки фіксуються dsn_hv_fix.py і повертаються restore_hv.py), решту — Freerouting із зазором HV 6,2 мм.
Прорізи (Edge.Cuts, 1 мм) — між контактами клемників 230 В і під оптопарами.
Повторний запуск стирає трасування низьковольтної частини (її робить route.sh).
"""
import json
import os
import re
import subprocess
import sys

import pcbnew

HERE = os.path.dirname(os.path.abspath(__file__))
NAME = "controller-s3"
PRJ = os.path.join(HERE, NAME)
OWN = "controller-s3"
PRETTY = os.path.join(PRJ, OWN + ".pretty")
KICAD = r"C:\Program Files\KiCad\8.0"
STD_FP = os.path.join(KICAD, "share", "kicad", "footprints")
CLI = os.path.join(KICAD, "bin", "kicad-cli.exe")

# ---------------------------------------------------------------- корпус і плата (як hardware/controller)
BX, BY = 100.0, 100.0
BW, BH = 84.0, 136.0
CX, CY = BX + BW / 2, BY + BH / 2
LOW_BOSS = [(CX + sx * 36, CY + sy * 26.25) for sy in (-1, 1) for sx in (-1, 1)]   # H1 H3 / H2 H4
TALL_BOSS_R, NOTCH_GAP = 3.5, 0.5
NOTCH_X = BW / 2 - 36 + TALL_BOSS_R + NOTCH_GAP       # 10
NOTCH_Y = (CY - 61) + TALL_BOSS_R + NOTCH_GAP - BY    # 11
OVERHANG = 3.0          # роз'єми торців — за край плати (до панелі), зауваження до розводки 2026-12-13

HV_W, REL_W, FIX_W = 0.5, 2.0, 0.5     # ширини доріжок: детектори, контакти реле (обидва шари), котушка


def mm(v):
    return pcbnew.FromMM(v)


def MM(v):
    return pcbnew.ToMM(v)


# ---------------------------------------------------------------- власні посадкові місця
def fp_file(name, descr, body, ref_at, val_at, attr="through_hole"):
    return ('(footprint "%s" (version 20240108) (generator "pcbnew") (generator_version "8.0") (layer "F.Cu")\n'
            '  (descr "%s")\n'
            '  (property "Reference" "REF**" (at %.3f %.3f 0) (layer "F.SilkS") (effects (font (size 1 1) (thickness 0.15))))\n'
            '  (property "Value" "%s" (at %.3f %.3f 0) (layer "F.Fab") (effects (font (size 1 1) (thickness 0.15))))\n'
            '  (attr %s)\n%s)\n') % (name, descr, ref_at[0], ref_at[1], name, val_at[0], val_at[1], attr, body)


def rect(x1, y1, x2, y2, layer, w=0.1):
    return '  (fp_rect (start %.3f %.3f) (end %.3f %.3f) (stroke (width %.2f) (type solid)) (fill none) (layer "%s"))\n' % (
        x1, y1, x2, y2, w, layer)


def ftext(s, x, y, layer, size=1.0):
    return '  (fp_text user "%s" (at %.3f %.3f 0) (layer "%s") (effects (font (size %.2f %.2f) (thickness 0.15))))\n' % (
        s, x, y, layer, size, size)


def tht(num, x, y, size=1.7, drill=1.0, shape=None):
    shape = shape or ("rect" if num == "1" else "circle")
    return '  (pad "%s" thru_hole %s (at %.3f %.3f) (size %.2f %.2f) (drill %.2f) (layers "*.Cu" "*.Mask"))\n' % (
        num, shape, x, y, size, size, drill)


def npth(x, y, d):
    return '  (pad "" np_thru_hole circle (at %.3f %.3f) (size %.2f %.2f) (drill %.2f) (layers "*.Cu" "*.Mask"))\n' % (
        x, y, d, d, d)


def fp_keepout(name, pts, layers=("F.Cu", "B.Cu")):
    return ('  (zone (net 0) (net_name "") (layers %s) (name "%s") (hatch edge 0.5)\n'
            '    (connect_pads (clearance 0)) (min_thickness 0.25) (filled_areas_thickness no)\n'
            '    (keepout (tracks not_allowed) (vias not_allowed) (pads allowed) (copperpour not_allowed) (footprints allowed))\n'
            '    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5))\n'
            '    (polygon (pts %s)))\n') % (" ".join('"%s"' % L for L in layers), name,
                                         " ".join("(xy %.3f %.3f)" % p for p in pts))


def socket_outline(x1, y1, x2, y2):
    return (rect(x1 - 0.15, y1 - 0.15, x2 + 0.15, y2 + 0.15, "F.SilkS", 0.12)
            + rect(x1 - 0.2, y1 - 0.2, x2 + 0.2, y2 + 0.2, "F.CrtYd", 0.05))


def write_footprints():
    os.makedirs(PRETTY, exist_ok=True)
    fps = {}
    # ESP32-S3-DevKitC-1 v1.1 (DXF Espressif): плата 25,4 × 62,87; ряди J1/J3 на 22,86; вивід 1 — за 1,57 від
    # краю з антеною, вивід 22 — за 7,96 від краю з USB. Початок — посередині між рядами на рівні виводу 1;
    # антена — угорі (−Y), USB — унизу. Виводи 1–22 — J1 (ліворуч), 23–44 — J3 (праворуч).
    b = ""
    for i in range(22):
        y = i * 2.54
        b += tht(str(i + 1), -11.43, y)
        b += tht(str(i + 23), 11.43, y)
    b += rect(-12.7, -1.57, 12.7, 61.3, "F.Fab")
    b += socket_outline(-12.7, -1.27, -10.16, 54.61) + socket_outline(10.16, -1.27, 12.7, 54.61)
    b += ftext("ANT", 0, 1.5, "F.Fab") + ftext("USB", 0, 59.5, "F.Fab")
    # антена модуля WROOM-1 — між рядами гнізд, без міді на обох шарах
    b += fp_keepout("ESP32-S3 antenna", [(-9.6, -1.57), (9.6, -1.57), (9.6, 6.5), (-9.6, 6.5)])
    fps["ESP32-S3-DevKitC-1"] = fp_file(
        "ESP32-S3-DevKitC-1", "ESP32-S3-DevKitC-1 N16R8 v1.1 у гніздах 2x22 2,54 мм, ряди 22,86 мм; під антеною — без міді",
        b, (0, -3.0), (0, 30))

    # DS3231 ZS-042, 39 × 22 мм, 6 штирів (32K SQW SCL SDA VCC GND) уздовж короткого краю
    b = ""
    for i in range(6):
        b += tht(str(i + 1), -6.35 + i * 2.54, 0)
    b += rect(-11.0, -2.0, 11.0, 37.0, "F.Fab") + socket_outline(-7.62, -1.27, 7.62, 1.27)
    b += ftext("DS3231", 0, 18.0, "F.Fab")
    fps["DS3231_Module_ZS-042"] = fp_file(
        "DS3231_Module_ZS-042", "Модуль RTC DS3231 ZS-042 39x22 мм на гнізді 1x6 2.54 мм", b, (0, 3.0), (0, 10))

    # MAX98357A (Adafruit), 17,78 × 19,05: 7 штирів LRC…VIN; 2 штирі динаміка в клемнику модуля (12,95 мм)
    b = ""
    for i in range(7):
        b += tht(str(i + 1), -7.62 + i * 2.54, 0)
    b += tht("8", -1.75, -12.954, 1.8, 1.1, "circle") + tht("9", 1.75, -12.954, 1.8, 1.1, "circle")
    b += rect(-8.89, -16.51, 8.89, 2.54, "F.Fab") + socket_outline(-8.89, -1.27, 8.89, 1.27)
    b += rect(-3.0, -14.3, 3.0, -11.6, "F.CrtYd", 0.05)
    fps["MAX98357A_Module"] = fp_file(
        "MAX98357A_Module", "Модуль MAX98357A 17.78x19.05 мм: гніздо 1x7 2.54 мм (LRC…VIN) + 2 штирі динаміка 3.5 мм",
        b, (0, 3.0), (0, -6))

    fps["MountingHole_3.2mm"] = fp_file(
        "MountingHole_3.2mm", "Отвір кріплення 3.2 мм без металізації під саморіз стійки корпусу",
        npth(0, 0, 3.2) + '  (fp_circle (center 0 0) (end 3.45 0) (stroke (width 0.05) (type solid))'
                          ' (fill none) (layer "F.CrtYd"))\n',
        (0, -4.2), (0, 4.2), "board_only exclude_from_pos_files exclude_from_bom")

    for n, t in fps.items():
        with open(os.path.join(PRETTY, n + ".kicad_mod"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(t)
    with open(os.path.join(PRJ, "fp-lib-table"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write('(fp_lib_table\n  (version 7)\n  (lib (name "%s")(type "KiCad")'
                 '(uri "${KIPRJMOD}/%s.pretty")(options "")(descr "Модулі контролера S3"))\n)\n' % (OWN, OWN))


# ---------------------------------------------------------------- нетліст
def read_netlist():
    net = os.path.join(PRJ, NAME + ".net.tmp")
    subprocess.run([CLI, "sch", "export", "netlist", "--format", "kicadsexpr", "-o", net,
                    os.path.join(PRJ, NAME + ".kicad_sch")], check=True, capture_output=True)
    t = open(net, encoding="utf-8").read()
    os.remove(net)
    comps = {}
    for m in re.finditer(r'\(comp \(ref "([^"]+)"\)\s*\(value "([^"]*)"\)\s*\(footprint "([^"]*)"\)(.*?)\(tstamps "([^"]+)"\)',
                         t, re.S):
        comps[m.group(1)] = dict(value=m.group(2), fp=m.group(3), uuid=m.group(5))
    nets = {}
    for name, body in re.findall(r'\(net \(code "?\d+"?\) \(name "([^"]*)"\)((?:\s*\(node[^\n]*\))+)', t):
        for ref, pin in re.findall(r'\(ref "([^"]+)"\) \(pin "([^"]+)"\)', body):
            nets[(ref, pin)] = name
    return comps, nets


# ---------------------------------------------------------------- допоміжне
B = None
FPS = {}
NETS = {}


def get_net(name):
    if name not in NETS:
        ni = pcbnew.NETINFO_ITEM(B, name)
        B.Add(ni)
        NETS[name] = ni
    return NETS[name]


def pad(ref, num):
    p = [q for q in FPS[ref].Pads() if q.GetNumber() == num][0]
    return MM(p.GetPosition().x), MM(p.GetPosition().y)


def pad_net(ref, num):
    return [q for q in FPS[ref].Pads() if q.GetNumber() == num][0].GetNetname()


def crt_bbox(fp):
    bb = None
    for it in fp.GraphicalItems():
        if it.GetLayer() == pcbnew.F_CrtYd:
            b = it.GetBoundingBox()
            if bb is None:
                bb = pcbnew.BOX2I(b.GetPosition(), b.GetSize())
            else:
                bb.Merge(b)
    return bb


def place(ref, x, y, ang=0):
    """Центр (початок) посадкового місця в (x, y)."""
    fp = FPS[ref]
    fp.SetOrientationDegrees(ang)
    fp.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))


def place_pad(ref, num, x, y, ang=0):
    """Вивід num — у точку (x, y)."""
    fp = FPS[ref]
    fp.SetOrientationDegrees(ang)
    fp.SetPosition(pcbnew.VECTOR2I(0, 0))
    px, py = pad(ref, num)
    fp.SetPosition(pcbnew.VECTOR2I(mm(x - px), mm(y - py)))


def orient(ref, test):
    """Перший кут із 0/90/180/270, за якого test(pad) істинне (pad — функція номер → (x, y) відносно початку)."""
    fp = FPS[ref]
    for a in (0, 90, 180, 270):
        fp.SetOrientationDegrees(a)
        fp.SetPosition(pcbnew.VECTOR2I(0, 0))
        if test(lambda n: pad(ref, n)):
            return a
    sys.exit("не знайшов поворот для %s" % ref)


def edge_row(refs, x, top, ang):
    """Роз'єми торця впритул один до одного (зазор 0,4), корпус виступає за край на OVERHANG."""
    for ref in refs:
        fp = FPS[ref]
        fp.SetOrientationDegrees(ang[ref])
        fp.SetPosition(pcbnew.VECTOR2I(0, 0))
        bb = crt_bbox(fp)
        dy = mm(BY - OVERHANG) - bb.GetTop() if top else mm(BY + BH + OVERHANG) - bb.GetBottom()
        fp.Move(pcbnew.VECTOR2I(mm(x) - bb.GetLeft(), dy))
        x += MM(bb.GetWidth()) + 0.4
    return x - 0.4


def track(net, pts, w, layers=(pcbnew.F_Cu,)):
    for layer in layers:
        for a, b in zip(pts, pts[1:]):
            if abs(a[0] - b[0]) < 1e-4 and abs(a[1] - b[1]) < 1e-4:
                continue
            t = pcbnew.PCB_TRACK(B)
            t.SetStart(pcbnew.VECTOR2I(mm(a[0]), mm(a[1])))
            t.SetEnd(pcbnew.VECTOR2I(mm(b[0]), mm(b[1])))
            t.SetWidth(mm(w))
            t.SetLayer(layer)
            t.SetNet(get_net(net))
            B.Add(t)


def via(net, x, y, d=0.9, drill=0.4):
    v = pcbnew.PCB_VIA(B)
    v.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
    v.SetWidth(mm(d))
    v.SetDrill(mm(drill))
    v.SetNet(get_net(net))
    B.Add(v)


def edge_rect(x1, y1, x2, y2, layer=None):
    s = pcbnew.PCB_SHAPE(B)
    s.SetShape(pcbnew.SHAPE_T_RECT)
    s.SetStart(pcbnew.VECTOR2I(mm(x1), mm(y1)))
    s.SetEnd(pcbnew.VECTOR2I(mm(x2), mm(y2)))
    s.SetLayer(layer if layer is not None else pcbnew.Edge_Cuts)
    s.SetWidth(mm(0.1 if layer is None else 0.15))
    B.Add(s)


def rule_area(name, pts, layers=(pcbnew.F_Cu, pcbnew.B_Cu)):
    z = pcbnew.ZONE(B)
    z.SetIsRuleArea(True)
    z.SetZoneName(name)
    z.SetDoNotAllowTracks(True)
    z.SetDoNotAllowVias(True)
    z.SetDoNotAllowCopperPour(True)
    z.SetDoNotAllowPads(False)
    z.SetDoNotAllowFootprints(False)
    ls = pcbnew.LSET()
    for L in layers:
        ls.AddLayer(L)
    z.SetLayerSet(ls)
    o = z.Outline()
    o.NewOutline()
    for x, y in pts:
        o.Append(mm(x), mm(y))
    B.Add(z)


SLOTS = []


def slot(x1, y1, x2, y2):
    """Проріз (фрезерується) + заборона доріжок над ним — Freerouting внутрішніх вирізів не бачить."""
    SLOTS.append((x1, y1, x2, y2))
    edge_rect(x1, y1, x2, y2)
    rule_area("slot", [(x1 - 0.3, y1 - 0.3), (x2 + 0.3, y1 - 0.3), (x2 + 0.3, y2 + 0.3), (x1 - 0.3, y2 + 0.3)])


def silk(txt, x, y, size=1.0, ang=0, layer=None, bold=False):
    t = pcbnew.PCB_TEXT(B)
    t.SetText(txt)
    t.SetLayer(layer if layer is not None else pcbnew.F_SilkS)
    t.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
    t.SetTextSize(pcbnew.VECTOR2I(mm(size), mm(size)))
    t.SetTextThickness(mm(0.15 * size if not bold else 0.22 * size))
    t.SetTextAngleDegrees(ang)
    B.Add(t)


def silk_poly(pts, w=0.2, closed=False):
    for a, b in zip(pts, pts[1:] + (pts[:1] if closed else [])):
        s = pcbnew.PCB_SHAPE(B)
        s.SetShape(pcbnew.SHAPE_T_SEGMENT)
        s.SetStart(pcbnew.VECTOR2I(mm(a[0]), mm(a[1])))
        s.SetEnd(pcbnew.VECTOR2I(mm(b[0]), mm(b[1])))
        s.SetLayer(pcbnew.F_SilkS)
        s.SetWidth(mm(w))
        B.Add(s)


def add_stadium(ps, t, extra):
    """Доріжка або перехідний t, розширені на extra, — многокутником у ps (у Python-обгортці KiCad 8
    PCB_TRACK.TransformShapeToPolygon вимагає ERROR_LOC, якого обгортка не дає)."""
    import math
    a, b = t.GetStart(), t.GetEnd()
    r = t.GetWidth() / 2 + extra
    dx, dy = b.x - a.x, b.y - a.y
    ang = math.atan2(dy, dx) if (dx or dy) else 0.0
    ps.NewOutline()
    for c, a0 in ((b, ang - math.pi / 2), (a, ang + math.pi / 2)):
        for k in range(17):
            f = a0 + math.pi * k / 16
            ps.Append(int(c.x + r * math.cos(f)), int(c.y + r * math.sin(f)))


def hv_keepout(hv, fix, gap=6.2):
    """Зони без низьковольтних доріжок і перехідних — до 6 мм від міді 230 В на БУДЬ-ЯКОМУ шарі (зазор DRC
    KiCad рахує лише в межах шару, а 6 мм — це й шлях по платі під оптопарою). Мідь HV і FIX у зоні
    лишається: її доріжки й перехідні вирізано з зони з запасом 0,3 мм — ближче інші кола не пустить зазор."""
    err = mm(0.01)
    reg = pcbnew.SHAPE_POLY_SET()
    for fp in B.GetFootprints():
        for p in fp.Pads():
            if p.GetNetname() in hv:
                p.TransformShapeToPolygon(reg, pcbnew.F_Cu if p.IsOnLayer(pcbnew.F_Cu) else pcbnew.B_Cu, mm(gap) + err, err)
    for t in B.GetTracks():
        if t.GetNetname() in hv:
            add_stadium(reg, t, mm(gap) + err)
    reg.Simplify(pcbnew.SHAPE_POLY_SET.PM_STRICTLY_SIMPLE)
    brd = pcbnew.SHAPE_POLY_SET()
    brd.NewOutline()
    for x, y in ((BX, BY), (BX + BW, BY), (BX + BW, BY + BH), (BX, BY + BH)):
        brd.Append(mm(x), mm(y))
    reg.BooleanIntersection(brd, pcbnew.SHAPE_POLY_SET.PM_FAST)
    keep = [reg, brd]
    for layer in (pcbnew.F_Cu, pcbnew.B_Cu):
        own = pcbnew.SHAPE_POLY_SET()
        for t in B.GetTracks():
            if t.GetNetname() in hv | fix and (t.GetClass() == "PCB_VIA" or t.GetLayer() == layer):
                add_stadium(own, t, mm(0.3))
        own.Simplify(pcbnew.SHAPE_POLY_SET.PM_FAST)
        z = pcbnew.ZONE(B)
        z.SetIsRuleArea(True)
        z.SetZoneName("230V")
        z.SetDoNotAllowTracks(True)
        z.SetDoNotAllowVias(True)
        z.SetDoNotAllowCopperPour(True)
        z.SetDoNotAllowPads(False)
        z.SetDoNotAllowFootprints(False)
        z.SetLayer(layer)
        o = z.Outline()
        o.Append(reg)
        o.BooleanSubtract(own, pcbnew.SHAPE_POLY_SET.PM_STRICTLY_SIMPLE)
        B.Add(z)
        keep.append(own)
    return keep


def tidy_silk(outline):
    """Шовкографія посадкових місць, що виходить за контур (роз'єми торців виступають на 3 мм), — геть:
    її однаково обріже виробник, а DRC рахує це зауваженням."""
    poly = pcbnew.SHAPE_POLY_SET()
    poly.NewOutline()
    for x, y in outline:
        poly.Append(mm(x), mm(y))
    poly.Deflate(mm(0.3), pcbnew.CORNER_STRATEGY_ROUND_ALL_CORNERS, mm(0.01))

    def inside(bb):
        return all(poly.Contains(pcbnew.VECTOR2I(x, y)) for x in (bb.GetLeft(), bb.GetRight())
                   for y in (bb.GetTop(), bb.GetBottom()))
    def over_slot(bb):
        return any(bb.GetLeft() < mm(x2 + 0.3) and bb.GetRight() > mm(x1 - 0.3) and
                   bb.GetTop() < mm(y2 + 0.3) and bb.GetBottom() > mm(y1 - 0.3) for x1, y1, x2, y2 in SLOTS)
    n = 0
    for fp in B.GetFootprints():
        for it in list(fp.GraphicalItems()):
            if it.GetLayer() == pcbnew.F_SilkS and (not inside(it.GetBoundingBox()) or over_slot(it.GetBoundingBox())):
                fp.Remove(it)
                n += 1
    return n


# ---------------------------------------------------------------- головне
def main():
    global B
    write_footprints()
    comps, nets = read_netlist()
    B = pcbnew.BOARD()
    ds = B.GetDesignSettings()
    ds.SetCopperLayerCount(2)
    ds.m_TrackMinWidth = mm(0.15)
    ds.m_MinClearance = mm(0.2)
    ds.m_ViasMinSize = mm(0.6)
    ds.m_MinThroughDrill = mm(0.3)
    ds.m_CopperEdgeClearance = mm(0.3)

    for ref, c in sorted(comps.items()):
        lib, name = c["fp"].split(":")
        fp = pcbnew.FootprintLoad(PRETTY if lib == OWN else os.path.join(STD_FP, lib + ".pretty"), name)
        if fp is None:
            sys.exit("немає посадкового місця %s" % c["fp"])
        fp.SetFPID(pcbnew.LIB_ID(lib, name))
        fp.SetReference(ref)
        fp.SetValue(c["value"])
        fp.SetPath(pcbnew.KIID_PATH("/" + c["uuid"]))
        B.Add(fp)
        for p in fp.Pads():
            n = nets.get((ref, p.GetNumber()))
            if n:
                p.SetNet(get_net(n))
        fp.SetExcludedFromBOM(False)              # як у символі
        FPS[ref] = fp
    for i, (x, y) in enumerate(LOW_BOSS):
        h = pcbnew.FootprintLoad(PRETTY, "MountingHole_3.2mm")
        h.SetFPID(pcbnew.LIB_ID(OWN, "MountingHole_3.2mm"))
        h.SetReference("H%d" % (i + 1))
        h.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
        B.Add(h)

    # ------------------------------------------------ торець 1 (Y = 100): J4 | J8 230 В | J9 реле
    ang = {"J4": 180, "J8": 180, "J9": 180}
    edge_row(["J4"], BX + NOTCH_X + 0.5, True, ang)
    j4r = max(pad("J4", n)[0] for n in "1234")
    # J8: найлівіший контакт (5) — за 6 мм від J4 (мідь до міді: пади 1,7 і 2,6)
    FPS["J8"].SetOrientationDegrees(180)
    x8 = j4r + 0.85 + 6.4 + 1.3
    edge_row(["J8"], 0, True, ang)
    dx = x8 - pad("J8", "5")[0]
    FPS["J8"].Move(pcbnew.VECTOR2I(mm(dx), 0))
    bb8 = crt_bbox(FPS["J8"])
    edge_row(["J9"], MM(bb8.GetRight()) + 0.4, True, ang)
    bb9 = crt_bbox(FPS["J9"])
    assert MM(bb9.GetRight()) <= BX + BW - NOTCH_X - 0.3, MM(bb9.GetRight())

    # ------------------------------------------------ торець 2 (Y = 236): J1 J2 J3 | USB DevKitC-1 | J5 J7
    ang2 = {"J1": 90, "J2": 0, "J3": 0, "J5": 0, "J7": 0}
    x = edge_row(["J1"], BX + NOTCH_X + 0.5, False, ang2)
    # ліва планка DevKitC-1 — одразу за гніздом живлення; J2/J3 — між планками під платою DevKitC-1
    u1x = x + 0.3 + 1.27 + 11.43 + 0.05
    u1y = BY + BH + 5.5 - 61.3              # USB — на 5,5 мм за край (примірка перехідника 2026-12-12)
    place("U1", u1x, u1y)
    edge_row(["J2", "J3"], u1x - 11.43 + 1.27 + 0.25, False, ang2)
    assert MM(crt_bbox(FPS["J3"]).GetRight()) <= u1x + 11.43 - 1.27 - 0.15
    edge_row(["J5", "J7"], u1x + 11.43 + 1.27 + 0.45, False, ang2)
    assert MM(crt_bbox(FPS["J7"]).GetRight()) <= BX + BW - NOTCH_X - 0.3, MM(crt_bbox(FPS["J7"]).GetRight())

    # ------------------------------------------------ детектори 230 В
    # колонки ланцюжків — під контактами J8 (L1 — 2, L2 — 3, L3 — 4, після УЗО — 5); оптопари — стовпчиком
    # ліворуч (входи праворуч, виходи до лівого краю), рядки: верхній — для найлівішої колонки (без перетинів)
    col = {n: pad("J8", p)[0] for n, p in ((1, "2"), (2, "3"), (3, "4"), (4, "5"))}
    row_y = {4: 124.73, 3: 132.73, 2: 150.73, 1: 158.73}       # між рядками 2 і 3 — отвір H1
    OX = 113.0
    y8 = pad("J8", "1")[1]
    n_pin = pad("J8", "1")
    NX = 124.6                                                  # вертикаль N (B.Cu)
    NN = pad_net("J8", "1")                                    # /MAINS_N
    track(NN, [n_pin, (n_pin[0], 107.6), (128.5, 107.6), (128.5, 116.0), (NX, 120.0), (NX, row_y[1] - 1.27)],
          HV_W, (pcbnew.B_Cu,))
    for n in (1, 2, 3, 4):
        cx_, yc = col[n], row_y[n]
        u = "U%d" % (n + 2)
        a = orient(u, lambda p: p("1")[0] > 0 and p("2")[0] > 0 and p("1")[1] > p("2")[1])
        place(u, OX, yc, a)
        p1, p2 = pad(u, "1"), pad(u, "2")
        # ланцюжок 4 × 120 к у колонці: порядок — за колами від контакту J8 до оптопари
        jp = {1: "2", 2: "3", 3: "4", 4: "5"}[n]
        cur, left, chain = pad_net("J8", jp), ["R%d%d" % (n, i) for i in range(1, 5)], [pad("J8", jp)]
        for i in range(4):
            r = [q for q in left if cur in (pad_net(q, "1"), pad_net(q, "2"))][0]
            left.remove(r)
            place(r, cx_, 111.6 + 3.9 * i, 90)
            pin_in = "1" if pad_net(r, "1") == cur else "2"
            pin_out = "2" if pin_in == "1" else "1"
            if pad(r, pin_in)[1] > pad(r, pin_out)[1]:
                place(r, cx_, 111.6 + 3.9 * i, 270)
            track(cur, [chain[-1], pad(r, pin_in)], HV_W)
            chain.append(pad(r, pin_out))
            cur = pad_net(r, pin_out)
        lnet = pad_net(u, "1")
        yl = p1[1]
        # світлодіод-індикатор між входами оптопари: катод — до L, анод — до N
        d = "D%d1" % n
        a = orient(d, lambda p: abs(p("1")[0] - p("2")[0]) < 1e-3 and p("1")[1] > p("2")[1])
        place(d, p1[0] + 3.7, yc, a)
        k_, a_ = pad(d, "1"), pad(d, "2")
        track(lnet, [chain[-1], (cx_, yl), p1], HV_W)
        track(lnet, [(k_[0], yl), k_], HV_W)
        # N: перехідний на вертикалі N → анод індикатора → вивід 2 оптопари
        via(NN, NX, p2[1], 1.0, 0.5)
        track(NN, [(NX, p2[1]), (a_[0], p2[1]), a_], HV_W)
        track(NN, [(a_[0], p2[1]), p2], HV_W)
        # вихід: електроліт ліворуч від оптопари, «+» — до колектора (4)
        c = "C%d1" % n
        a = orient(c, lambda p: p("1")[0] > p("2")[0] and abs(p("1")[1] - p("2")[1]) < 1e-3)
        place(c, 103.6, yc, a)
        # проріз під оптопарою (між входом і виходом)
        slot(OX - 0.5, yc - 2.6, OX + 0.5, yc + 2.6)

    # ------------------------------------------------ реле: контакти вгору, NC ліворуч (під J9.3)
    a = orient("K1", lambda p: p("3")[1] < p("1")[1] - 10 and p("4")[0] < p("3")[0])
    com_x = pad("J9", "2")[0]
    place_pad("K1", "1", com_x, 127.0, a)
    for jp, kp in (("3", "4"), ("2", "1"), ("1", "3")):
        track(pad_net("K1", kp), [pad("J9", jp), pad("K1", kp)], REL_W, (pcbnew.F_Cu, pcbnew.B_Cu))
    # коло котушки (FIX): котушка + (5) → ліворуч і вниз → R10 і катод D4; котушка − (2) → праворуч і вниз → D4, Q1
    c5, c2 = pad("K1", "5"), pad("K1", "2")
    place("D4", com_x, 136.5, 0)
    dk, da = pad("D4", "1"), pad("D4", "2")
    if dk[0] > da[0]:
        place("D4", com_x, 136.5, 180)
        dk, da = pad("D4", "1"), pad("D4", "2")
    xl, xr = c5[0], c2[0]               # прямо вниз: до COM 3,9 мм, до детектора L1 понад 6 мм
    a = orient("R10", lambda p: abs(p("1")[0] - p("2")[0]) < 1e-3 and p("1")[1] < p("2")[1])
    place("R10", xl, 140.2, a)
    cp = pad_net("K1", "5")
    track(cp, [c5, (xl, c5[1]), (xl, dk[1]), dk], FIX_W)
    track(cp, [(xl, dk[1]), pad("R10", "1")], FIX_W)
    cn = pad_net("K1", "2")
    a = orient("Q1", lambda p: p("3")[1] < p("1")[1])
    place_pad("Q1", "3", xr, 141.0, a)
    track(cn, [c2, (xr, c2[1]), (xr, da[1]), da], FIX_W)
    track(cn, [(xr, da[1]), pad("Q1", "3")], FIX_W)
    place("R7", xr - 7.0, 146.0, 0)
    place("R8", xr - 3.2, 146.5, 90)          # не під пади SOT-23_Handsoldering
    place("R9", 171.5, 136.0, 90)
    place("D5", 171.5, 140.0, 90)

    # ------------------------------------------------ модулі й решта
    place("A1", 173.0, 150.0, 0)          # DS3231: гніздо вгорі, модуль — до y 184,6
    place("A2", 160.0, 213.0, 0)          # MAX98357A: штирі динаміка вгорі (y 200)
    place("D3", 150.6, 222.3, 0)          # світлодіод стану
    place("D2", 156.6, 222.3, 0)          # світлодіод помилки
    place("R6", 151.9, 217.4, 0)
    place("R2", 157.9, 217.4, 0)
    # RS-485 — під DevKitC-1 між планками
    place("U2", u1x, 203.0, 0)
    place("C1", u1x, 197.6, 0)
    place("JP2A", u1x - 4.0, 197.6, 0)          # 0 Ом: +5 В (SN75176B)
    place("JP2B", u1x - 4.0, 194.8, 0)          # 0 Ом: +3,3 В (SP3485) — лише одна з двох
    for ref, (x_, y_, a_) in {"JP2A": (u1x - 7.6, 197.6, 0), "JP2B": (u1x - 7.6, 194.8, 0),
                              "R8": (xr - 3.2, 144.0, 0)}.items():
        r_ = FPS[ref].Reference()
        r_.SetTextSize(pcbnew.VECTOR2I(mm(0.8), mm(0.8)))
        r_.SetTextThickness(mm(0.12))
        r_.SetTextAngleDegrees(a_)
        r_.SetPosition(pcbnew.VECTOR2I(mm(x_), mm(y_)))
    place("R3", u1x - 6.5, 203.0, 90)
    place("R4", u1x - 6.5, 208.0, 90)
    place("R5", u1x + 6.5, 208.0, 90)
    place("JP1", 116.0, 198.0, 90)            # не під DevKitC-1: штирі вищі за зазор під модулем
    place("R1", u1x + 5.0, 220.5, 0)
    # живлення
    place_pad("C2", "1", 103.2, 206.0, 0)
    place("D1", 106.0, 214.5, 0)
    place("C3", 106.0, 218.8, 0)
    # J6 (резерв, XH-8 вертикальний) — уздовж лівого краю
    FPS["J6"].SetOrientationDegrees(90)
    FPS["J6"].SetPosition(pcbnew.VECTOR2I(0, 0))
    bb = crt_bbox(FPS["J6"])
    FPS["J6"].Move(pcbnew.VECTOR2I(mm(BX + 0.5) - bb.GetLeft(), mm(164.0) - bb.GetTop()))

    # ------------------------------------------------ прорізи між контактами 230 В
    xs = sorted(pad("J8", n)[0] for n in "12345") + sorted(pad("J9", n)[0] for n in "123")
    for a_, b_ in zip(xs, xs[1:]):              # між фазами — до 400 В: проріз між кожною парою контактів
        m = (a_ + b_) / 2
        slot(m - 0.5, BY + 0.8, m + 0.5, y8 + 4.2)

    # ------------------------------------------------ контур із вирізами під високі стійки
    pts = [(BX + NOTCH_X, BY), (BX + BW - NOTCH_X, BY), (BX + BW - NOTCH_X, BY + NOTCH_Y), (BX + BW, BY + NOTCH_Y),
           (BX + BW, BY + BH - NOTCH_Y), (BX + BW - NOTCH_X, BY + BH - NOTCH_Y), (BX + BW - NOTCH_X, BY + BH),
           (BX + NOTCH_X, BY + BH), (BX + NOTCH_X, BY + BH - NOTCH_Y), (BX, BY + BH - NOTCH_Y),
           (BX, BY + NOTCH_Y), (BX + NOTCH_X, BY + NOTCH_Y)]
    for a_, b_ in zip(pts, pts[1:] + pts[:1]):
        s = pcbnew.PCB_SHAPE(B)
        s.SetShape(pcbnew.SHAPE_T_SEGMENT)
        s.SetStart(pcbnew.VECTOR2I(mm(a_[0]), mm(a_[1])))
        s.SetEnd(pcbnew.VECTOR2I(mm(b_[0]), mm(b_[1])))
        s.SetLayer(pcbnew.Edge_Cuts)
        s.SetWidth(mm(0.1))
        B.Add(s)

    # ------------------------------------------------ класи кіл і правила
    hv_refs = {"J8", "J9"} | {"R%d%d" % (n, i) for n in range(1, 5) for i in range(1, 5)} | \
              {"D%d1" % n for n in range(1, 5)}
    hv = set()
    for ref in hv_refs:
        for p in FPS[ref].Pads():
            if p.GetNetname():
                hv.add(p.GetNetname())
    for n in range(3, 7):
        hv |= {pad_net("U%d" % n, "1"), pad_net("U%d" % n, "2")}
    relay_hv = {pad_net("K1", n) for n in ("1", "3", "4")}
    hv |= relay_hv
    fix = {pad_net("K1", "2"), pad_net("K1", "5")}
    assert not (hv & fix) and "GND" not in hv and "+5V" not in fix, (hv & fix)

    _keep = hv_keepout(hv, fix)

    # ------------------------------------------------ шовкографія
    for ref in ("J8", "J9"):
        pass
    labels8 = {"5": "RCD", "4": "L3", "3": "L2", "2": "L1", "1": "N"}
    for n, t in labels8.items():
        x_, y_ = pad("J8", n)
        silk(t, x_, y_ + 3.7, 0.9)
    for n, t in {"3": "NC", "2": "COM", "1": "NO"}.items():
        x_, y_ = pad("J9", n)
        silk(t, x_, y_ + 3.7, 0.9)
    for ref in ("J8", "J9"):                   # роз'єми підписані контактами — позначення лише на Fab
        FPS[ref].Reference().SetLayer(pcbnew.F_Fab)
    r = FPS["J6"].Reference()
    r.SetTextAngleDegrees(90)
    r.SetPosition(pcbnew.VECTOR2I(mm(109.2), mm(175.0)))
    # рамка мережевої частини: детектори й контакти реле (коло котушки, ключ і індикатор — поза нею)
    # ліворуч — між J4 і J8, далі вниз уздовж прорізів під оптопарами (оптопари стоять на межі — там розрив)
    silk_poly([(125.2, 101.0), (125.2, 114.6), (114.3, 114.6), (114.3, row_y[4] - 3.2)], 0.25)
    ys = sorted(row_y.values())
    for y1_, y2_ in zip(ys, ys[1:]):
        silk_poly([(114.3, y1_ + 3.2), (114.3, y2_ - 3.2)], 0.25)
    silk_poly([(114.3, ys[-1] + 3.2), (114.3, 162.6), (152.6, 162.6), (152.6, 133.4), (172.6, 133.4), (172.6, 101.0)],
              0.25)
    silk("220 V", 149.6, 150.0, 1.5, 90, bold=True)
    silk("Domovyk controller S3 v1.0", 160.5, 190.6, 1.0)

    tidy_silk(pts)

    out = os.path.join(PRJ, NAME + ".kicad_pcb")
    pcbnew.SaveBoard(out, B)
    write_project(hv, fix, relay_hv)       # після SaveBoard: той переписує .kicad_pro без класів кіл
    print("OK", out)
    for r in ("J4", "J8", "J9", "J1", "J2", "J3", "J5", "J7"):
        bb = crt_bbox(FPS[r])
        print("  %-3s X %.2f…%.2f (від лівого краю %.2f…%.2f)" % (r, MM(bb.GetLeft()), MM(bb.GetRight()),
                                                                  MM(bb.GetLeft()) - BX, MM(bb.GetRight()) - BX))
    print("  U1 центр x %.2f, USB-край y %.2f" % (u1x, u1y + 61.3))


def write_project(hv, fix, relay_hv):
    pro = os.path.join(PRJ, NAME + ".kicad_pro")
    cfg = json.load(open(os.path.join(HERE, "espnow-relay", "espnow-relay.kicad_pro"), encoding="utf-8"))
    cfg["meta"]["filename"] = NAME + ".kicad_pro"
    ns = cfg["net_settings"]
    base = [c for c in ns["classes"] if c["name"] == "Default"][0]

    def cls(name, clr, w):
        c = dict(base)
        c.update(name=name, clearance=clr, track_width=w)
        return c
    ns["classes"] = [cls("Default", 0.2, 0.25), cls("Power", 0.2, 0.5), cls("HV", 0.6, HV_W), cls("FIX", 0.2, FIX_W)]
    pats = [{"netclass": "Power", "pattern": n} for n in ("+5V", "+3V3", "GND")]
    pats += [{"netclass": "HV", "pattern": n} for n in sorted(hv)]
    pats += [{"netclass": "FIX", "pattern": n} for n in sorted(fix)]
    ns["netclass_patterns"] = pats
    ns.pop("netclass_assignments", None)
    for k in ("sheets", "text_variables"):
        cfg.pop(k, None)
    json.dump(cfg, open(pro, "w", encoding="utf-8", newline="\n"), indent=2, ensure_ascii=False)
    rel = " || ".join("B.NetName == '%s'" % n for n in sorted(relay_hv))
    with open(os.path.join(PRJ, NAME + ".kicad_dru"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("(version 1)\n"
                 "# Freerouting звужує сигнальні траси біля контактів до 0,187 мм — для виробника (мін. 0,127) допустимо\n"
                 '(rule "track_min"\n  (constraint track_width (min 0.15mm)))\n\n'
                 "# Мідь 230 В (детектори, контакти реле) — від низьковольтної не ближче 6 мм (подвійна ізоляція)\n"
                 '(rule "230V - LV 6mm"\n  (condition "A.NetClass == \'HV\' && B.NetClass != \'HV\'")\n'
                 "  (constraint clearance (min 6mm)))\n\n"
                 "# Коло котушки реле — до його ж контактів не ближче 3 мм (у самого реле між виводами 3,6 мм);\n"
                 "# до детекторів 230 В — як решта низьковольтної, 6 мм\n"
                 '(rule "relay coil - contacts 3mm"\n  (condition "A.NetClass == \'FIX\' && (%s)")\n'
                 "  (constraint clearance (min 3mm)))\n" % rel)


if __name__ == "__main__":
    main()
