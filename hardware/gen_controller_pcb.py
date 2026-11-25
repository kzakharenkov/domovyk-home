# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov
"""Генерує плату основного контролера (KiCad 8) у двох варіантах виготовлення.

Запуск (Python із KiCad, у ньому є pcbnew):
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" hardware/gen_controller_pcb.py fab
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" hardware/gen_controller_pcb.py cnc

    fab — заводська двошарова: controller/controller.kicad_pcb;
    cnc — двошарова під фрезерування (площадки ≥ 2 мм, зазор 0,4 мм): окремий проєкт
          controller/controller_cnc.kicad_pro/.kicad_pcb (схема — копія controller.kicad_sch).

1. Пише власні посадкові місця модулів у controller/controller.pretty.
2. Бере нетліст зі схеми (kicad-cli) і розставляє елементи під корпус Ambox D150A.
3. Без трасування: траси прокладає tools/pcb/route.sh (PCB_PROFILE=fab|cnc), повторний запуск їх зітре.

Розміри, позначені «ЗВІРИТИ», взяті з фото/типових модулів — перевірити штангенциркулем.
"""
import json
import os
import re
import shutil
import subprocess
import sys

import pcbnew

HERE = os.path.dirname(os.path.abspath(__file__))
PRJ = os.path.join(HERE, "controller")
PRETTY = os.path.join(PRJ, "controller.pretty")
KICAD = r"C:\Program Files\KiCad\8.0"
STD_FP = os.path.join(KICAD, "share", "kicad", "footprints")
CLI = os.path.join(KICAD, "bin", "kicad-cli.exe")

# варіанти виготовлення: файл плати, правила DRC, найменша площадка THT
VARIANTS = {
    "fab": dict(name="controller", pad_min=0.0, clearance=0.2, track_min=0.15, via=(0.6, 0.3),
                dru='# Freerouting звужує сигнальні траси біля контактів до 0,187 мм — для виробника (мін. 0,127 мм) допустимо\n'
                    '(rule "track_min"\n  (constraint track_width (min 0.15mm)))\n'),
    "cnc": dict(name="controller_cnc", pad_min=2.0, clearance=0.4, track_min=0.4, via=(2.0, 0.9),
                dru='# Фрезерування: ізоляція 0,4 мм (0,39 — допуск округлення Freerouting); траси 0,6 мм,\n'
                    '# біля контактів Freerouting звужує їх до 0,36 мм — для V-фрези прийнятно\n'
                    '(rule "cnc_track"\n  (constraint track_width (min 0.35mm)))\n'
                    '(rule "cnc_clearance"\n  (constraint clearance (min 0.39mm)))\n'),
}

# ---------------------------------------------------------------- корпус і плата
# Внутрішні розміри D150A: 86 × 138 мм; плата з зазором 1 мм з кожного боку.
BX, BY = 100.0, 100.0          # лівий верхній кут плати
BW, BH = 84.0, 136.0
CX, CY = BX + BW / 2, BY + BH / 2
LOW_BOSS = [(CX + sx * 36, CY + sy * 26.25) for sx in (-1, 1) for sy in (-1, 1)]   # 72 × 52,5 — кріплення
TALL_BOSS = [(CX + sx * 36, CY + sy * 61) for sx in (-1, 1) for sy in (-1, 1)]     # 72 × 122 — обхід
TALL_BOSS_R = 3.5              # ЗВІРИТИ: радіус високих кутових стійок
NOTCH_GAP = 0.5                # зазор плати до стійки
NOTCH_X = BX + BW / 2 - 36 + TALL_BOSS_R + NOTCH_GAP - BX   # ширина вирізу від краю (по X)
NOTCH_Y = (CY - 61) + TALL_BOSS_R + NOTCH_GAP - BY          # глибина вирізу від торця (по Y)


# ---------------------------------------------------------------- посадкові місця
def fp_text_file(name, descr, body, ref_at, val_at, attr="through_hole"):
    return ('(footprint "%s" (version 20240108) (generator "pcbnew") (generator_version "8.0") (layer "F.Cu")\n'
            '  (descr "%s")\n'
            '  (property "Reference" "REF**" (at %.3f %.3f 0) (layer "F.SilkS") (effects (font (size 1 1) (thickness 0.15))))\n'
            '  (property "Value" "%s" (at %.3f %.3f 0) (layer "F.Fab") (effects (font (size 1 1) (thickness 0.15))))\n'
            '  (attr %s)\n%s)\n') % (name, descr, ref_at[0], ref_at[1], name, val_at[0], val_at[1], attr, body)


def rect(x1, y1, x2, y2, layer, w=0.1):
    return '  (fp_rect (start %.3f %.3f) (end %.3f %.3f) (stroke (width %.2f) (type solid)) (fill none) (layer "%s"))\n' % (
        x1, y1, x2, y2, w, layer)


def line(x1, y1, x2, y2, layer, w=0.12):
    return '  (fp_line (start %.3f %.3f) (end %.3f %.3f) (stroke (width %.2f) (type solid)) (layer "%s"))\n' % (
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


def keepout(name, pts, tracks=True, vias=True, pour=True, footprints=False, layers=("F.Cu", "B.Cu")):
    na = lambda b: "not_allowed" if b else "allowed"
    return ('  (zone (net 0) (net_name "") (layers %s) (name "%s") (hatch edge 0.5)\n'
            '    (connect_pads (clearance 0)) (min_thickness 0.25) (filled_areas_thickness no)\n'
            '    (keepout (tracks %s) (vias %s) (pads allowed) (copperpour %s) (footprints %s))\n'
            '    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5))\n'
            '    (polygon (pts %s)))\n') % (" ".join('"%s"' % L for L in layers), name,
                                         na(tracks), na(vias), na(pour), na(footprints),
                                         " ".join("(xy %.3f %.3f)" % p for p in pts))


def box_outline(x1, y1, x2, y2, crt=None):
    """Контур модуля — лише на Fab: модулі стоять над роз'ємами, і їхні контури на шовкографії неминуче
    перетинали б чужі (виробник не приймає перекриттів шовкографії). Модуль стоїть на гніздах ~10 мм над
    платою, тож CrtYd і шовкографія охоплюють лише гнізда (crt = x1, y1, x2, y2): під модулем — низькі SMD."""
    c = crt or (x1, y1, x2, y2)
    return rect(x1, y1, x2, y2, "F.Fab") + socket_outline(*c)


def socket_outline(x1, y1, x2, y2):
    return (rect(x1 - 0.15, y1 - 0.15, x2 + 0.15, y2 + 0.15, "F.SilkS", 0.12)
            + rect(x1 - 0.3, y1 - 0.3, x2 + 0.3, y2 + 0.3, "F.CrtYd", 0.05))


def write_footprints():
    os.makedirs(PRETTY, exist_ok=True)
    fps = {}

    # ESP32 DOIT DevKit V1, 30 виводів: ряди 25,4 мм, крок 2,54. Початок — центр поля виводів.
    # Антена — угорі (−Y), USB — унизу. Ліворуч 1 EN … 15 VIN, праворуч 30 GPIO23 … 16 3V3 (як у символі).
    b = ""
    for i in range(15):
        y = -17.78 + i * 2.54
        b += tht(str(i + 1), -12.7, y)
        b += tht(str(30 - i), 12.7, y)
    # courtyard — лише смуги гнізд: між рядами під піднятим DevKit стоять низькі деталі (J6, C2, RS-485)
    b += box_outline(-14.15, -25.7, 14.15, 26.9, (-14.0, -19.1, -11.4, 19.1))
    b += socket_outline(11.4, -19.1, 14.0, 19.1)
    b += rect(-9, -25.7, 9, -19.3, "F.Fab")
    b += ftext("ANT", 0, -22.5, "F.SilkS") + ftext("USB", 0, 24.5, "F.SilkS")
    b += ftext("EN", -10.2, -17.78, "F.SilkS", 0.8) + ftext("VIN", -10.0, 17.78, "F.SilkS", 0.8)
    b += ftext("D23", 10.0, -17.78, "F.SilkS", 0.8) + ftext("3V3", 10.0, 17.78, "F.SilkS", 0.8)
    b += keepout("ESP32 antenna", [(-14.15, -25.7), (14.15, -25.7), (14.15, -18.9), (-14.15, -18.9)])
    fps["ESP32_DevKit_30pin"] = fp_text_file(
        "ESP32_DevKit_30pin", "DOIT ESP32 DevKit V1 30 pin, гнізда 2x15 2.54 мм, ряди 25.4 мм; під антеною — без міді",
        b, (0, -27.5), (0, 0))

    # Детектор 220 В (DAT226, EL817), 72 × 15 мм. Клемник VCC/OUT/GND замінено штирями, крок 5,0 мм
    # (ЗВІРИТИ). Початок — середній контакт; модуль тягнеться в +Y до клемника AC (68 мм, ЗВІРИТИ).
    b = tht("1", -5.0, 0, 2.0, 1.1) + tht("2", 0, 0, 2.0, 1.1) + tht("3", 5.0, 0, 2.0, 1.1)
    b += box_outline(-7.5, -4.0, 7.5, 68.0, (-7.5, -1.5, 7.5, 1.5))
    b += npth(4.0, 62.5, 3.2)                       # ЗВІРИТИ: отвір під стійку біля клемника AC
    b += line(-7.5, 28.0, 7.5, 28.0, "F.Fab")
    b += ftext("VCC", -5.0, 2.5, "F.SilkS", 0.8) + ftext("OUT", 0, 2.5, "F.SilkS", 0.8) + ftext("GND", 5.0, 2.5, "F.SilkS", 0.8)
    b += ftext("220V AC", 0, 60.0, "F.SilkS", 1.2)
    # Низ модуля не ізольований і під напругою 220 В: на верхньому шарі під усім модулем (із запасом 1 мм)
    # немає ні доріжок, ні перехідних, ні заливки — лише власні штирі. Нижній шар відділений склотекстолітом.
    b += keepout("220V detector", [(-8.5, -5.0), (8.5, -5.0), (8.5, 69.0), (-8.5, 69.0)], layers=("F.Cu",))
    fps["AC_Detector_Module"] = fp_text_file(
        "AC_Detector_Module", "Модуль детектора 220 В DAT226 (EL817), 72x15 мм, штирі 3x5.0 мм замість клемника",
        b, (0, -5.5), (0, 34))

    # microSD HW-125, 45 × 28 мм, 6 штирів 2,54 (GND VCC MISO MOSI SCK CS) уздовж короткого краю,
    # картка — на протилежному краю (ЗВІРИТИ відстань ряду від краю: 2,5 мм). Початок — центр ряду.
    b = ""
    for i in range(6):
        b += tht(str(i + 1), -6.35 + i * 2.54, 0)
    b += box_outline(-14.0, -2.5, 14.0, 42.5, (-8.0, -1.4, 8.0, 1.4))
    b += rect(-6.0, 42.5, 6.0, 44.5, "F.Fab")       # картка, що виступає
    b += ftext("microSD", 0, 30.0, "F.SilkS")       # не ближче до краю: під модулем — J4/J5
    fps["MicroSD_Module_HW-125"] = fp_text_file(
        "MicroSD_Module_HW-125", "Модуль microSD HW-125 45x28 мм на гніздах 1x6 2.54 мм", b, (0, -4), (0, 20))

    # DS3231 ZS-042, 39 × 22 мм, 6 штирів (32K SQW SCL SDA VCC GND) уздовж короткого краю, CR2032 знизу.
    b = ""
    for i in range(6):
        b += tht(str(i + 1), -6.35 + i * 2.54, 0)
    b += box_outline(-11.0, -2.0, 11.0, 37.0, (-8.0, -1.4, 8.0, 1.4))
    b += ftext("DS3231", 0, 18.0, "F.SilkS")
    fps["DS3231_Module_ZS-042"] = fp_text_file(
        "DS3231_Module_ZS-042", "Модуль RTC DS3231 ZS-042 39x22 мм на гніздах 1x6 2.54 мм; під модулем — лише низькі SMD",
        b, (0, -3.5), (0, 10))

    # MAX98357A, плата 17,78 × 19,05 мм (габарити й клемник — за файлом плати Adafruit, «Adafruit MAX98357
    # Breakout.brd»): 7 штирів за 2,54 мм від краю. Порядок — за модулем користувача (звірено 2026-11-02):
    # згори, клемником угору, зліва направо LRC BCLK DIN GAIN SD GND VIN (у файлі Adafruit — навпаки).
    # Клемник 3,5 мм за 12,95 мм від штирів — у нього впаяти 2 штирі; полярність динаміка неважлива.
    # Початок — середній штир.
    b = ""
    for i in range(7):
        b += tht(str(i + 1), -7.62 + i * 2.54, 0)
    b += tht("8", -1.75, -12.954, 1.8, 1.1, "circle") + tht("9", 1.75, -12.954, 1.8, 1.1, "circle")
    b += box_outline(-8.89, -16.51, 8.89, 2.54, (-8.89, -16.51, 8.89, 2.54))
    b += ftext("SPK+", -4.2, -10.6, "F.SilkS", 0.8) + ftext("SPK-", 4.2, -10.6, "F.SilkS", 0.8)
    b += ftext("LRC", -7.62, -2.0, "F.SilkS", 0.8) + ftext("VIN", 7.62, -2.0, "F.SilkS", 0.8)
    fps["MAX98357A_Module"] = fp_text_file(
        "MAX98357A_Module", "Модуль MAX98357A 17.78x19.05 мм: гнізда 1x7 2.54 мм (LRC…VIN) + 2 штирі динаміка 3.5 мм",
        b, (0, 3.6), (0, -6))

    # отвір кріплення ⌀3,2 — лише на платі (у схемі його немає); власний, щоб не розходився з бібліотекою
    fps["MountingHole_3.2mm"] = fp_text_file(
        "MountingHole_3.2mm", "Отвір кріплення 3.2 мм без металізації під саморіз стійки корпусу",
        npth(0, 0, 3.2) + '  (fp_circle (center 0 0) (end 3.45 0) (stroke (width 0.05) (type solid))'
                          ' (fill none) (layer "F.CrtYd"))\n',
        (0, -4.2), (0, 4.2), "board_only exclude_from_pos_files exclude_from_bom")

    for n, t in fps.items():
        with open(os.path.join(PRETTY, n + ".kicad_mod"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(t)
    with open(os.path.join(PRJ, "fp-lib-table"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write('(fp_lib_table\n  (version 7)\n  (lib (name "controller")(type "KiCad")'
                 '(uri "${KIPRJMOD}/controller.pretty")(options "")(descr "Модулі контролера"))\n)\n')


# ---------------------------------------------------------------- нетліст
def read_netlist():
    net = os.path.join(PRJ, "controller.net.tmp")
    subprocess.run([CLI, "sch", "export", "netlist", "--format", "kicadsexpr", "-o", net,
                    os.path.join(PRJ, "controller.kicad_sch")], check=True, capture_output=True)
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


# ---------------------------------------------------------------- розміщення
# (ref): (x, y, кут) — x/y центру посадкового місця, кут KiCad (проти годинникової).
# Торець 1 (Y = 100): клемники AC детекторів і картка SD. Торець 2 (Y = 236): гніздо 5 В і XH.
PLACE = {
    "A3": (118.5, 168.0, 180), "A4": (134.5, 168.0, 180),           # клемник AC — у торець 1
    "A5": (159.5, 144.0, 180),                                      # картка — у торець 1 (модуль на 1,5 мм углиб:
                                                                    # картка виступає ~2 мм)
    "U1": (159.65, 209.1, 0),                                       # USB — у торець 2, антена всередину
    "A1": (137.0, 184.0, 270),                                      # DS3231 поперек, штирі праворуч (далі від H2)
    "A2": (156.0, 173.0, 0),                                        # MAX98357A над антеною DevKit
    "J7": (168.0, 150.5, 0),                                        # динамік, XH-2
    "J6": (104.0, 166.0, 90),                                       # резервні входи, XH-6 — уздовж лівого краю
    # підтяжки входів 34–39 — під DevKit, навпроти своїх пінів (лівий ряд, x = 146,95)
    "R8": (151.5, 193.86, 0), "R9": (151.5, 196.4, 0), "R6": (151.5, 198.94, 0), "R7": (151.5, 201.48, 0),
    # RS-485
    "U2": (119.0, 205.0, 90), "C1": (113.5, 200.5, 90), "R3": (125.0, 200.5, 90), "R4": (125.0, 209.5, 90),
    "R5": (113.5, 210.0, 90), "JP1": (119.0, 214.0, 0),
    # живлення: C2 — високий, не під модулями
    "C2": (105.5, 206.5, 0), "D1": (105.5, 214.0, 0), "C3": (105.5, 218.0, 0),
    # DS18B20; світлодіод за J2/J3 (на довгих ніжках над роз'ємами)
    "R1": (128.5, 216.0, 0), "D2": (132.5, 221.2, 0), "R2": (127.5, 219.5, 0),
}
# Позначення, що за замовчуванням налазять на сусідню шовкографію: (dx, dy від центру, кут тексту)
REF_AT = {
    "R6": (4.0, 0, 0), "R7": (4.0, 0, 0), "R8": (4.0, 0, 0), "R9": (4.0, 0, 0),   # крок 2,54 — праворуч
    "C3": (4.0, 0, 0), "J6": (5.0, 0, 90),
}
# Роз'єми на торцях: (посилання зліва направо, X лівого краю, торець 1?)
EDGE_GAP = 0.4
EDGE_ROT = {"J1": 90}
EDGE_ROWS = [
    (["J1", "J2", "J3"], BX + 10.0 + 0.5, False),     # торець 2, далі — USB DevKit
    (["J4", "J5"], 144.0, True),                      # торець 1, під модулем SD: I2C (XH-4) і GPIO (XH-5)
]


def mm(v):
    return pcbnew.FromMM(v)


def crt_bbox(fp):
    bb = None
    for it in fp.GraphicalItems():
        if it.GetLayer() == pcbnew.F_CrtYd:
            b = it.GetBoundingBox()
            if bb is None:
                bb = b
            else:
                bb.Merge(b)
    return bb


def main():
    vname = sys.argv[1] if len(sys.argv) > 1 else "fab"
    V = VARIANTS[vname]
    write_footprints()
    comps, nets = read_netlist()

    board = pcbnew.BOARD()
    ds = board.GetDesignSettings()
    ds.SetCopperLayerCount(2)
    ds.m_TrackMinWidth = mm(V["track_min"])
    ds.m_MinClearance = mm(V["clearance"])
    ds.m_ViasMinSize = mm(V["via"][0])     # cnc: перехідний — отвір під дротинку з пайкою з обох боків
    ds.m_MinThroughDrill = mm(V["via"][1])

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
        path = PRETTY if lib == "controller" else os.path.join(STD_FP, lib + ".pretty")
        fp = pcbnew.FootprintLoad(path, name)
        if fp is None:
            sys.exit("немає посадкового місця %s" % c["fp"])
        fp.SetFPID(pcbnew.LIB_ID(lib, name))
        fp.SetReference(ref)
        fp.SetValue(c["value"])
        fp.SetPath(pcbnew.KIID_PATH("/" + c["uuid"]))
        board.Add(fp)
        for pad in fp.Pads():
            n = nets.get((ref, pad.GetNumber()))
            if n:
                pad.SetNet(get_net(n))
        fps[ref] = fp

    # отвори кріплення (низькі стійки, саморіз ~2,9 мм у отвір ⌀2,4)
    for i, (x, y) in enumerate(LOW_BOSS):
        h = pcbnew.FootprintLoad(PRETTY, "MountingHole_3.2mm")
        h.SetFPID(pcbnew.LIB_ID("controller", "MountingHole_3.2mm"))
        h.SetReference("H%d" % (i + 1))
        h.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
        board.Add(h)

    for ref, (x, y, a) in PLACE.items():
        fps[ref].SetOrientationDegrees(a)
        fps[ref].SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
    for ref, (dx, dy, a) in REF_AT.items():
        p = fps[ref].GetPosition()
        fps[ref].Reference().SetPosition(pcbnew.VECTOR2I(p.x + mm(dx), p.y + mm(dy)))
        fps[ref].Reference().SetTextAngleDegrees(a)

    # фрезерування: площадки THT не менші за pad_min (крок 2,5 → ізоляція 0,5)
    for fp in fps.values():
        for pad in fp.Pads():
            if V["pad_min"] and pad.GetAttribute() == pcbnew.PAD_ATTRIB_PTH:
                sz = pad.GetSize()
                pad.SetSize(pcbnew.VECTOR2I(max(sz.x, mm(V["pad_min"])), max(sz.y, mm(V["pad_min"]))))

    # роз'єми на торцях: корпуси впритул до краю, зліва направо з інтервалом EDGE_GAP
    for refs, x, top in EDGE_ROWS:
        for ref in refs:
            fp = fps[ref]
            fp.SetOrientationDegrees(EDGE_ROT.get(ref, 180 if top else 0))
            fp.SetPosition(pcbnew.VECTOR2I(0, 0))
            bb = crt_bbox(fp)
            dy = mm(BY) - bb.GetTop() if top else mm(BY + BH) - bb.GetBottom()
            fp.Move(pcbnew.VECTOR2I(mm(x) - bb.GetLeft(), dy))
            x += pcbnew.ToMM(bb.GetWidth()) + EDGE_GAP
        print("ряд %s: до X = %.1f" % (",".join(refs), x - EDGE_GAP))
    gap = EDGE_GAP

    # контур із вирізами під високі стійки
    pts = [(BX + NOTCH_X, BY), (BX + BW - NOTCH_X, BY), (BX + BW - NOTCH_X, BY + NOTCH_Y), (BX + BW, BY + NOTCH_Y),
           (BX + BW, BY + BH - NOTCH_Y), (BX + BW - NOTCH_X, BY + BH - NOTCH_Y), (BX + BW - NOTCH_X, BY + BH),
           (BX + NOTCH_X, BY + BH), (BX + NOTCH_X, BY + BH - NOTCH_Y), (BX, BY + BH - NOTCH_Y),
           (BX, BY + NOTCH_Y), (BX + NOTCH_X, BY + NOTCH_Y)]
    for a, b in zip(pts, pts[1:] + pts[:1]):
        s = pcbnew.PCB_SHAPE(board)
        s.SetShape(pcbnew.SHAPE_T_SEGMENT)
        s.SetStart(pcbnew.VECTOR2I(mm(a[0]), mm(a[1])))
        s.SetEnd(pcbnew.VECTOR2I(mm(b[0]), mm(b[1])))
        s.SetLayer(pcbnew.Edge_Cuts)
        s.SetWidth(mm(0.1))
        board.Add(s)

    out = os.path.join(PRJ, V["name"] + ".kicad_pcb")
    pcbnew.SaveBoard(out, board)
    with open(os.path.join(PRJ, V["name"] + ".kicad_dru"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("(version 1)\n" + V["dru"])
    if V["name"] != "controller":
        # окремий проєкт KiCad: .kicad_pro і схема — копії основних (схема генерується gen_controller_sch.py)
        for ext in (".kicad_pro", ".kicad_sch"):
            shutil.copyfile(os.path.join(PRJ, "controller" + ext), os.path.join(PRJ, V["name"] + ext))
        # фрезерована плата: площадки свідомо збільшені (не як у бібліотеці), шовкографію не друкують
        pro = os.path.join(PRJ, V["name"] + ".kicad_pro")
        with open(pro, encoding="utf-8") as fh:
            cfg = json.load(fh)
        sev = cfg.setdefault("board", {}).setdefault("design_settings", {}).setdefault("rule_severities", {})
        sev.update({"lib_footprint_mismatch": "ignore", "silk_over_copper": "ignore"})
        with open(pro, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(cfg, fh, indent=2, ensure_ascii=False)
    print("OK", out, "роз'єми торця 2: інтервал %.2f мм" % gap)


if __name__ == "__main__":
    main()
