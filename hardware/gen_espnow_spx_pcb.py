# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Генерує плату датчика подій espnow-sensor-spx (KiCad 8) під корпус N8A.

Запуск (Python із KiCad, у ньому є pcbnew):
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" hardware/gen_espnow_spx_pcb.py

1. Бере нетліст зі схеми espnow-sensor-spx/espnow-spx.kicad_sch (kicad-cli).
2. Великі деталі (ESP-12F, касети AAA, роз'єми, кнопки, C4, геркони) ставить за таблицею FIXED,
   дрібні SMD — жадібно: кожну якомога ближче до вже поставлених деталей, з якими вона з'єднана.
3. Без трасування: траси прокладає tools/pcb/route.sh (PCB_PROFILE=fab), повторний запуск їх зітре.

Корпус N8A: плата 58 × 100 мм (рев. F; було 54 × 100 — отвори не ставали на бобишки), отвори M3 50 × 90
між центрами; над платою 17,7 мм до кришки, під нею
5,3 мм до дна — знизу лише SMD (і виводи THT). Назовні виходить лише кабель J3.
"""
import json
import os
import re
import subprocess
import sys

import pcbnew

HERE = os.path.dirname(os.path.abspath(__file__))
PRJ = os.path.join(HERE, "espnow-sensor-spx")
NAME = "espnow-spx"
KICAD = r"C:\Program Files\KiCad\8.0"
STD_FP = os.path.join(KICAD, "share", "kicad", "footprints")
CLI = os.path.join(KICAD, "bin", "kicad-cli.exe")
LOCAL_LIB = {"espnow": os.path.join(PRJ, "espnow.pretty")}

BX, BY = 100.0, 100.0          # лівий верхній кут плати
BW, BH = 58.0, 100.0          # рев. F: бобишки N8A — 50 × 90 між центрами (вимір 2026-12-07)
EDGE = 0.6                     # відступ courtyard від краю плати
GAP = 1.2                      # зазор між courtyard сусідніх деталей
REF_SIZE = 0.8                 # висота позначень на шовкографії
REF_H = 1.1                    # смуга над деталлю, яку займає позначення

# ---------------------------------------------------------------- великі деталі
# ref: (бік, кут, x, y, прив'язка)
#   прив'язка "org" — (x, y) — початок посадкового місця;
#   прив'язка "box" — (x, y) — лівий верхній кут courtyard після повороту.
FIXED = {
    # отвори M3 по кутах (кріплення гвинтами по краях плати)
    "H1": ("F", 0, 4.0, 5.0, "org"), "H2": ("F", 0, 54.0, 5.0, "org"),
    "H3": ("F", 0, 4.0, 95.0, "org"), "H4": ("F", 0, 54.0, 95.0, "org"),
    # ESP-12F — антеною до верхнього торця, далі від касет
    "U2": ("F", 0, 29.0, 13.4, "org"),
    # три касети поперек плати на нижньому торці, послідовно: BT1+ ліворуч … BT3− праворуч
    "BT1": ("F", 0, 6.7, 56.1, "org"),
    "BT2": ("F", 180, 51.4, 70.25, "org"),
    "BT3": ("F", 0, 6.7, 84.4, "org"),
    # геркони — на лівому краю, один над одним з обох боків (як на espnow-sensor)
    "SW2": ("F", 90, 1.0, 8.9, "box"),
    "SW4": ("B", 90, 1.0, 8.9, "box"),
    # роз'єми — уздовж правого краю: програмування, виносний датчик, контакт
    "J1": ("F", 90, 50.6, 8.55, "box"),
    "J3": ("F", 90, 50.6, 27.05, "box"),
    "J2": ("F", 90, 50.6, 40.55, "box"),
    # гачки ключниці (рев. G) — ліворуч від ESP, між герконом SW2 і виводами U2
    "J4": ("F", 90, 8.6, 9.6, "box"),
    # під ESP: C4, кнопки, C2
    "C4": ("F", 0, 2.8, 38.3, "box"),
    "SW1": ("F", 0, 14.6, 40.9, "box"),
    "SW3": ("F", 0, 25.2, 40.9, "box"),
    "C2": ("F", 0, 36.0, 43.5, "box"),
    # точки вимірювання INA226 (сонце) — над C2, ліворуч від J3
    "TP1": ("F", 0, 39.0, 37.1, "box"),
    "TP2": ("F", 0, 43.0, 37.1, "box"),
}
# позначення великих деталей: (dx, dy від центру courtyard, кут тексту) або "above" — над courtyard
REF_AT = {
    "BT1": (0, -3.0, 0), "BT2": (0, -3.0, 0), "BT3": (0, -3.0, 0),
    "SW2": (0, 0, 90), "SW4": (0, 0, 90),
    "J1": (-4.6, 0, 90), "J3": (-4.6, 0, 90), "J2": (-4.6, 0, 90), "J4": (4.4, 0, 90),
    "C4": (-2.8, -2.6, 0), "C2": (0, -3.4, 0),
    "SW1": "above", "SW3": "above",
    "TP1": (0, -2.4, 0), "TP2": (0, -2.4, 0),
    "U2": (0, 2.0, 0),
}

# деталі, що з'єднані лише з живленням/землею — ставити біля виводу іншої деталі
HINT = {
    "C3": ("U5", "5"), "C10": ("U5", "5"), "C9": ("U5", "1"),
    "C5": ("U3", "6"), "C1": ("U1", "1"), "C16": ("J3", "1"), "C11": ("U2", "2"),
}
# блок ключниці (рев. G) — окремою групою на звороті під касетами BT2/BT3, щоб не розсувати решту
KEYS = ["R42", "R43", "R44", "R45", "R46", "R47", "R48", "R49", "D9", "D10", "D11", "D12", "U6", "C18"]
ZONE = {r: ("B", 6.0, 63.0, 52.0, 80.0) for r in KEYS}     # бік, x1, y1, x2, y2 (від кута плати)
SIDE_PENALTY = {"F": 0.0, "B": 0.5}        # мм «штрафу» за бік (верх трохи кращий — менше перехідних)
NET_W = {"GND": 0.0, "VCC": 0.25, "Power": 0.25}


def mm(v):
    return pcbnew.FromMM(v)


def tomm(v):
    return pcbnew.ToMM(v)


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
    # «не ставити» зі схеми — у нетліст не потрапляє, тож читаємо символи прямо
    sch = open(os.path.join(PRJ, NAME + ".kicad_sch"), encoding="utf-8").read()
    for m in re.finditer(r'\(dnp yes\).*?\(property "Reference" "([^"]+)"', sch, re.S):
        if m.group(1) in comps:
            comps[m.group(1)]["dnp"] = True
    return comps, nets


# ---------------------------------------------------------------- геометрія
class Box:
    def __init__(self, x1, y1, x2, y2):
        self.x1, self.y1, self.x2, self.y2 = x1, y1, x2, y2

    def hit(self, o, g=0.0):
        return not (self.x2 + g <= o.x1 or o.x2 + g <= self.x1 or self.y2 + g <= o.y1 or o.y2 + g <= self.y1)

    def move(self, dx, dy):
        return Box(self.x1 + dx, self.y1 + dy, self.x2 + dx, self.y2 + dy)


def crt_box(fp):
    lay = pcbnew.B_CrtYd if fp.IsFlipped() else pcbnew.F_CrtYd
    bb = None
    for it in fp.GraphicalItems():
        if it.GetLayer() == lay:
            b = it.GetBoundingBox()
            if bb is None:
                bb = b
            else:
                bb.Merge(b)
    if bb is None:
        bb = fp.GetBoundingBox(False, False)
    return Box(tomm(bb.GetLeft()), tomm(bb.GetTop()), tomm(bb.GetRight()), tomm(bb.GetBottom()))


def set_side_rot(fp, side, rot):
    if (side == "B") != fp.IsFlipped():
        fp.SetLayerAndFlip(pcbnew.B_Cu if side == "B" else pcbnew.F_Cu)
    fp.SetOrientationDegrees(rot)


def main():
    comps, nets = read_netlist()

    board = pcbnew.BOARD()
    ds = board.GetDesignSettings()
    ds.SetCopperLayerCount(2)
    ds.m_TrackMinWidth = mm(0.2)       # потрапляє в DSN: Freerouting не звужує траси нижче
    ds.m_MinClearance = mm(0.2)
    ds.m_ViasMinSize = mm(0.6)
    ds.m_MinThroughDrill = mm(0.3)

    netinfo = {}

    def get_net(name):
        if name not in netinfo:
            ni = pcbnew.NETINFO_ITEM(board, name)
            board.Add(ni)
            netinfo[name] = ni
        return netinfo[name]

    fps = {}
    for ref, c in sorted(comps.items()):
        lib, name = c["fp"].split(":")
        path = LOCAL_LIB.get(lib) or os.path.join(STD_FP, lib + ".pretty")
        fp = pcbnew.FootprintLoad(path, name)
        if fp is None:
            sys.exit("немає посадкового місця %s" % c["fp"])
        fp.SetFPID(pcbnew.LIB_ID(lib, name))
        fp.SetReference(ref)
        fp.SetValue(c["value"])
        fp.SetPath(pcbnew.KIID_PATH("/" + c["uuid"]))
        fp.SetDNP(bool(c.get("dnp")))
        board.Add(fp)
        for pad in fp.Pads():
            n = nets.get((ref, pad.GetNumber()))
            if n:
                pad.SetNet(get_net(n))
        r = fp.Reference()
        r.SetTextSize(pcbnew.VECTOR2I(mm(REF_SIZE), mm(REF_SIZE)))
        r.SetTextThickness(mm(0.12))
        fps[ref] = fp

    occupied = {"F": [], "B": []}       # courtyard + смуга позначення
    pads_tht = []                       # отвори — перешкода на обох боках
    keep = []                           # зони, де не можна нічого (антена ESP)

    def put_ref(fp, box):
        """Позначення — над courtyard, горизонтально."""
        r = fp.Reference()
        r.SetTextAngleDegrees(0)
        r.SetPosition(pcbnew.VECTOR2I(mm((box.x1 + box.x2) / 2), mm(box.y1 - REF_H / 2)))

    def register(fp, side, with_ref=True):
        b = crt_box(fp)
        full = Box(b.x1, b.y1 - (REF_H if with_ref else 0), b.x2, b.y2)
        occupied[side].append(full)
        for pad in fp.Pads():
            if pad.GetAttribute() in (pcbnew.PAD_ATTRIB_PTH, pcbnew.PAD_ATTRIB_NPTH):
                pb = pad.GetBoundingBox()
                pads_tht.append(Box(tomm(pb.GetLeft()), tomm(pb.GetTop()), tomm(pb.GetRight()), tomm(pb.GetBottom())))
        if with_ref:
            put_ref(fp, b)
        return b

    # ---- великі деталі
    for ref, (side, rot, x, y, anchor) in FIXED.items():
        fp = fps[ref]
        set_side_rot(fp, side, rot)
        if anchor == "org":
            fp.SetPosition(pcbnew.VECTOR2I(mm(BX + x), mm(BY + y)))
        else:
            fp.SetPosition(pcbnew.VECTOR2I(0, 0))
            b = crt_box(fp)
            fp.Move(pcbnew.VECTOR2I(mm(BX + x - b.x1), mm(BY + y - b.y1)))
        b = crt_box(fp)
        if ref.startswith("H"):
            occupied["F"].append(b)
            occupied["B"].append(b)
            fp.Reference().SetVisible(False)
            pads_tht.append(b)
            continue
        if REF_AT.get(ref) == "above":
            register(fp, side)
            continue
        register(fp, side, with_ref=False)
        dx, dy, a = REF_AT.get(ref, (0, 0, 0))
        r = fp.Reference()
        r.SetTextAngleDegrees(a)
        r.SetPosition(pcbnew.VECTOR2I(mm((b.x1 + b.x2) / 2 + dx), mm((b.y1 + b.y2) / 2 + dy)))
    # антена ESP-12F: без міді й деталей на обох боках
    u2 = fps["U2"].GetPosition()
    ant = Box(tomm(u2.x) - 8.12, tomm(u2.y) - 12.12, tomm(u2.x) + 8.12, tomm(u2.y) - 4.8)
    keep.append(ant)
    occupied["B"].append(ant)

    # ---- дрібні SMD
    def pad_pos(ref, num):
        for p in fps[ref].Pads():
            if p.GetNumber() == num:
                q = p.GetPosition()
                return tomm(q.x), tomm(q.y)

    placed = set(FIXED)
    todo = [r for r in fps if r not in placed]

    def links(ref):
        """[(x, y, вага)] — виводи вже поставлених деталей у тих самих колах."""
        out = []
        for p in fps[ref].Pads():
            n = p.GetNetname()
            w = NET_W.get(n, 1.0)
            if not n or w == 0 or n.startswith("unconnected"):
                continue
            for o in placed:
                for q in fps[o].Pads():
                    if q.GetNetname() == n:
                        pp = q.GetPosition()
                        out.append((tomm(pp.x), tomm(pp.y), w))
        if ref in HINT and HINT[ref][0] in placed:
            x, y = pad_pos(*HINT[ref])
            out.append((x, y, 3.0))
        return out

    inner = Box(BX + EDGE, BY + EDGE, BX + BW - EDGE, BY + BH - EDGE)

    def free(side, box):
        if box.x1 < inner.x1 or box.y1 < inner.y1 or box.x2 > inner.x2 or box.y2 > inner.y2:
            return False
        if any(box.hit(o, GAP) for o in occupied[side]):
            return False
        if any(box.hit(o, 0.3) for o in pads_tht):
            return False
        return True

    while todo:
        todo.sort(key=lambda r: -sum(w for _, _, w in links(r)))
        ref = todo.pop(0)
        fp = fps[ref]
        L = links(ref)
        if L:
            sw = sum(w for _, _, w in L)
            tx = sum(x * w for x, _, w in L) / sw
            ty = sum(y * w for _, y, w in L) / sw
        else:
            tx, ty = BX + BW / 2, BY + 35
        best = None
        # сітка 0,5 мм навколо цілі, від ближчих точок до дальших
        grid = sorted(((abs(BX + i * 0.5 - tx) + abs(BY + j * 0.5 - ty), BX + i * 0.5, BY + j * 0.5)
                       for i in range(int(BW / 0.5) + 1) for j in range(int(BH / 0.5) + 1)))
        z = ZONE.get(ref)
        if z:
            tx = min(max(tx, BX + z[1]), BX + z[3])
            ty = min(max(ty, BY + z[2]), BY + z[4])
            grid = sorted(((abs(BX + i * 0.5 - tx) + abs(BY + j * 0.5 - ty), BX + i * 0.5, BY + j * 0.5)
                           for i in range(int(BW / 0.5) + 1) for j in range(int(BH / 0.5) + 1)))
        for side in ((z[0],) if z else ("F", "B")):
            for rot in (0, 90):
                set_side_rot(fp, side, rot)
                fp.SetPosition(pcbnew.VECTOR2I(0, 0))
                b0 = crt_box(fp)
                w, h = b0.x2 - b0.x1, b0.y2 - b0.y1
                for d, cx, cy in grid:
                    d += SIDE_PENALTY[side]
                    if best and d >= best[0]:
                        break
                    box = Box(cx - w / 2, cy - h / 2 - REF_H, cx + w / 2, cy + h / 2)
                    if z and not (box.x1 >= BX + z[1] and box.y1 >= BY + z[2] and box.x2 <= BX + z[3]
                                  and box.y2 <= BY + z[4]):
                        continue
                    if free(side, box):
                        best = (d, side, rot, cx, cy)
                        break
        if not best:
            sys.exit("немає місця для %s" % ref)
        d, side, rot, cx, cy = best
        set_side_rot(fp, side, rot)
        fp.SetPosition(pcbnew.VECTOR2I(0, 0))
        b0 = crt_box(fp)
        fp.Move(pcbnew.VECTOR2I(mm(cx - (b0.x1 + b0.x2) / 2), mm(cy - (b0.y1 + b0.y2) / 2)))
        register(fp, side)
        placed.add(ref)
        print("%-4s %s %3d (%.1f, %.1f)" % (ref, side, rot, cx - BX, cy - BY))

    # ---- контур
    pts = [(BX, BY), (BX + BW, BY), (BX + BW, BY + BH), (BX, BY + BH)]
    for a, b in zip(pts, pts[1:] + pts[:1]):
        s = pcbnew.PCB_SHAPE(board)
        s.SetShape(pcbnew.SHAPE_T_SEGMENT)
        s.SetStart(pcbnew.VECTOR2I(mm(a[0]), mm(a[1])))
        s.SetEnd(pcbnew.VECTOR2I(mm(b[0]), mm(b[1])))
        s.SetLayer(pcbnew.Edge_Cuts)
        s.SetWidth(mm(0.1))
        board.Add(s)

    out = os.path.join(PRJ, NAME + ".kicad_pcb")
    # SaveBoard переписує й .kicad_pro (лише з налаштуваннями плати — без ERC, схеми, класів кіл),
    # тож зберігаємо проєкт користувача і переносимо в нього тільки правила плати
    pro = os.path.join(PRJ, NAME + ".kicad_pro")
    old = json.load(open(pro, encoding="utf-8")) if os.path.exists(pro) else None
    pcbnew.SaveBoard(out, board)
    if old is not None:
        new = json.load(open(pro, encoding="utf-8"))
        rules = old.setdefault("board", {}).setdefault("design_settings", {}).setdefault("rules", {})
        nr = new.get("board", {}).get("design_settings", {}).get("rules", {})
        for k in ("min_clearance", "min_track_width", "min_via_diameter", "min_through_hole_diameter"):
            if k in nr:
                rules[k] = round(nr[k], 4)
        with open(pro, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(old, fh, indent=2, ensure_ascii=False)
            fh.write("\n")
    with open(os.path.join(PRJ, NAME + ".kicad_dru"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write('(version 1)\n# Freerouting звужує сигнальні траси біля контактів до 0,187 мм — для виробника (мін. 0,127 мм) допустимо\n'
                 '(rule "track_min"\n  (constraint track_width (min 0.15mm)))\n')
    print("OK", out)


if __name__ == "__main__":
    main()
