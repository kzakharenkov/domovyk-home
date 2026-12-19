# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Генерує hardware/controller-s3/controller-s3.kicad_sch (KiCad 8) — контролер на ESP32-S3-DevKitC-1, плата для
виробника (2026-12-13).

Запуск:  python hardware/gen_controller_s3_sch.py
Виводи — як у прошивці controller_s3; входи L2/L3 і реле — на колишніх виводах SD (прошивка підтримує їх з
2026-12-14). Помічники — як у gen_mains_detector_sch.py.
Повторний запуск перезаписує ручні правки схеми.
"""
import io
import os
import random
import re
import uuid

KICAD_SYMBOLS = r"C:\Program Files\KiCad\8.0\share\kicad\symbols"
OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "controller-s3")
PROJECT = "controller-s3"

G = 2.54
rnd = random.Random(20261213)


def uid():
    return str(uuid.UUID(int=rnd.getrandbits(128), version=4))


ROOT = uid()
FONT = "(effects (font (size 1.27 1.27)))"
HIDE = "(effects (font (size 1.27 1.27)) (hide yes))"


def f(v):
    s = ("%.4f" % v).rstrip("0").rstrip(".")
    return "0" if s in ("-0", "") else s


# ---------------------------------------------------------------- бібліотека
lib_symbols = {}   # lib_id -> текст
lib_pins = {}      # lib_id -> {number: (x, y)} у координатах символу (Y вгору)


def std_symbol(lib, name):
    """Копіює символ зі стандартної бібліотеки KiCad (без extends)."""
    lib_id = "%s:%s" % (lib, name)
    if lib_id in lib_symbols:
        return lib_id
    text = io.open(os.path.join(KICAD_SYMBOLS, lib + ".kicad_sym"), encoding="utf-8").read()
    start = text.index('\t(symbol "%s"\n' % name)
    depth = 0
    i = start + 1
    while True:
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                break
        i += 1
    block = text[start + 1:i + 1].replace('(symbol "%s"' % name, '(symbol "%s"' % lib_id, 1)
    assert "(extends" not in block, lib_id
    pins = {}
    for m in re.finditer(r'\(pin\s+\w+\s+\w+\s*\(at\s+([-\d.]+)\s+([-\d.]+)\s+\d+\).*?\(number\s+"([^"]+)"',
                         block, re.S):
        pins[m.group(3)] = (float(m.group(1)), float(m.group(2)))
    lib_symbols[lib_id] = block
    lib_pins[lib_id] = pins
    return lib_id


# ------------------------------------------------------------------- аркуш
items = []
ref_counter = {}
POWER = {"GND": ("power", "GND"), "+5V": ("power", "+5V"), "+3V3": ("power", "+3V3")}


def rot(px, py, r):
    """Зміщення виводу на аркуші (Y вниз) для символу, поверненого на r° проти годинникової."""
    x, y = px, -py
    for _ in range((r // 90) % 4):
        x, y = y, -x
    return x, y


def instance(lib_id, ref, value, x, y, pin_numbers, ref_at, val_at, hide_ref=False, footprint="", r=0,
             val_hide=False, mirror=None):
    a = r if r in (90, 270) else 0   # кут властивості компенсує поворот символу — текст горизонтальний
    mi = " (mirror %s)" % mirror if mirror else ""
    out = ['(symbol (lib_id "%s") (at %s %s %d)%s (unit 1) (exclude_from_sim no) (in_bom yes) (on_board yes) (dnp no) (uuid "%s")'
           % (lib_id, f(x), f(y), r, mi, uid()),
           '(property "Reference" "%s" (at %s %s %d) %s)' % (ref, f(ref_at[0]), f(ref_at[1]), a, HIDE if hide_ref else LEFT),
           '(property "Value" "%s" (at %s %s %d) %s)' % (value, f(val_at[0]), f(val_at[1]), a, HIDE if val_hide else LEFT),
           '(property "Footprint" "%s" (at %s %s 0) %s)' % (footprint, f(x), f(y), HIDE),
           '(property "Datasheet" "" (at %s %s 0) %s)' % (f(x), f(y), HIDE)]
    for n in pin_numbers:
        out.append('(pin "%s" (uuid "%s"))' % (n, uid()))
    out.append('(instances (project "%s" (path "/%s" (reference "%s") (unit 1)))))' % (PROJECT, ROOT, ref))
    items.append("\n".join(out))


LEFT = "(effects (font (size 1.27 1.27)) (justify left))"


def part(lib_id, ref, value, x, y, footprint, r=0, label_at=None, mirror=None):
    """Ставить символ; повертає {номер виводу: (x, y)} на аркуші. Підписи — праворуч від тіла.
    mirror (лише з r = 0): 'x' — догори дриґом, 'y' — зліва направо."""
    def mp(px, py):
        return (-px if mirror == "y" else px), (-py if mirror == "x" else py)
    pins = {n: (x + rot(*mp(px, py), r)[0], y + rot(*mp(px, py), r)[1]) for n, (px, py) in lib_pins[lib_id].items()}
    PINPTS.extend(pins.values())
    lx, ly = label_at if label_at else (x + 2.54, y)
    instance(lib_id, ref, value, x, y, list(lib_pins[lib_id].keys()), (lx, ly - 1.27), (lx, ly + 1.27),
             footprint=footprint, r=r, mirror=mirror)
    return pins


WIRES = []        # [(x1, y1, x2, y2)] — у текст переводяться в finalize_wires()
JUNCS = set()     # явні вузли (точки відгалужень)
PINPTS = []       # кінці виводів — для автоматичних вузлів і перевірки


def k(x, y):
    return (round(x, 3), round(y, 3))


def wire(x1, y1, x2, y2):
    if k(x1, y1) != k(x2, y2):
        WIRES.append((x1, y1, x2, y2))


def path(*pts):
    for a, b in zip(pts, pts[1:]):
        wire(a[0], a[1], b[0], b[1])


def junction(x, y):
    JUNCS.add(k(x, y))


def finalize_wires():
    """Розбиває провідники в точках відгалужень (кінці інших провідників, явні вузли) і ставить
    вузли там, де сходяться ≥ 3 з'єднання. Вивід посеред провідника — помилка розміщення."""
    pts = set(JUNCS)
    for x1, y1, x2, y2 in WIRES:
        pts.add(k(x1, y1))
        pts.add(k(x2, y2))

    def inside(p, w):
        x1, y1, x2, y2 = w
        if k(x1, y1) == p or k(x2, y2) == p:
            return False
        if abs(x1 - x2) < 1e-6:
            return abs(p[0] - x1) < 1e-3 and min(y1, y2) < p[1] < max(y1, y2)
        if abs(y1 - y2) < 1e-6:
            return abs(p[1] - y1) < 1e-3 and min(x1, x2) < p[0] < max(x1, x2)
        return False

    out = []
    for w in WIRES:
        cut = sorted([p for p in pts if inside(p, w)], key=lambda p: abs(p[0] - w[0]) + abs(p[1] - w[1]))
        chain = [k(w[0], w[1])] + cut + [k(w[2], w[3])]
        out += [(a[0], a[1], b[0], b[1]) for a, b in zip(chain, chain[1:])]
    for p in PINPTS:
        for w in out:
            assert not inside(k(*p), w), "вивід посеред провідника: %s" % (p,)
    count = {}
    for x1, y1, x2, y2 in out:
        for q in (k(x1, y1), k(x2, y2)):
            count[q] = count.get(q, 0) + 1
    for p in PINPTS:
        q = k(*p)
        if q in count:
            count[q] += 1
    for x1, y1, x2, y2 in out:
        items.append('(wire (pts (xy %s %s) (xy %s %s)) (stroke (width 0) (type default)) (uuid "%s"))'
                     % (f(x1), f(y1), f(x2), f(y2), uid()))
    for q, n in sorted(count.items()):
        if n >= 3:
            items.append('(junction (at %s %s) (diameter 0) (color 0 0 0 0) (uuid "%s"))' % (f(q[0]), f(q[1]), uid()))


def label(name, x, y, right=True):
    items.append('(label "%s" (at %s %s %d) (effects (font (size 1.27 1.27)) (justify %s bottom)) (uuid "%s"))'
                 % (name, f(x), f(y), 0 if right else 180, "left" if right else "right", uid()))


def no_connect(x, y):
    items.append('(no_connect (at %s %s) (uuid "%s"))' % (f(x), f(y), uid()))


def text(s, x, y, size=1.27, color=""):
    c = " (color %s)" % color if color else ""
    items.append('(text "%s" (exclude_from_sim no) (at %s %s 0) (effects (font (size %s %s)%s) (justify left bottom)) (uuid "%s"))'
                 % (s.replace("\n", "\\n"), f(x), f(y), f(size), f(size), c, uid()))


def power(net, x, y, toward=None):
    """Символ живлення. toward='R'/'L' — повернутий убік (від виводу модуля назовні)."""
    lib, name = POWER[net]
    lib_id = std_symbol(lib, name)
    n = ref_counter["#PWR"] = ref_counter.get("#PWR", 0) + 1
    PINPTS.append((x, y))
    if toward is None:
        dy = -3.81 if name != "GND" else 5.08
        instance(lib_id, "#PWR%02d" % n, name, x, y, ["1"], (x, y), (x - 1.27 * len(name) / 2, y + dy), hide_ref=True)
        return
    gnd = name == "GND"
    r = {("R", True): 90, ("L", True): 270, ("R", False): 270, ("L", False): 90}[(toward, gnd)]
    # у поверненого символу KiCad перетворює й вирівнювання підпису — значення ховаємо,
    # а назву мережі пишемо звичайним текстом (його не повертає)
    instance(lib_id, "#PWR%02d" % n, name, x, y, ["1"], (x, y), (x, y), hide_ref=True, r=r, val_hide=True)
    tw = 1.05 * len(name)
    off = 3.0 if gnd else 3.6
    tx = x + off + 0.3 if toward == "R" else x - off - 0.3 - tw
    text(name, tx, y + 0.6, color="0 132 132 1")   # колір значень символів у стандартній темі


def pwr_flag(x, y):
    lib_id = std_symbol("power", "PWR_FLAG")
    n = ref_counter["#FLG"] = ref_counter.get("#FLG", 0) + 1
    PINPTS.append((x, y))
    instance(lib_id, "#FLG%02d" % n, "PWR_FLAG", x, y, ["1"], (x, y), (x - 4, y - 5.08), hide_ref=True,
             val_hide=True)


def gnd_at(x, y, stub=G):
    """GND під точкою: вертикальний відвід вниз і символ."""
    wire(x, y, x, y + stub)
    power("GND", x, y + stub)


def pwr_at(net, x, y, stub=G):
    """+5V / +3V3 над точкою: відвід вгору і символ."""
    wire(x, y, x, y - stub)
    power(net, x, y - stub)


def net_at(net, x, y, right):
    if net in POWER:
        power(net, x, y)
    else:
        label(net, x, y, right)





box_defs = {}


def box_symbol(name, prefix, left, right, half_w, descr=""):
    """Прямокутний символ модуля/роз'єму. left/right: [(номер, назва, тип)]."""
    lib_id = "Cloudless:" + name
    rows = max(len(left), len(right))
    top = ((rows - 1) // 2) * G
    h_top = top + G
    h_bot = top - (rows - 1) * G - G
    w = half_w * G
    out = ['(symbol "%s" (pin_names (offset 1.016)) (exclude_from_sim no) (in_bom yes) (on_board yes)' % lib_id,
           '(property "Reference" "%s" (at 0 %s 0) %s)' % (prefix, f(h_top + 1.27), FONT),
           '(property "Value" "%s" (at 0 %s 0) %s)' % (name, f(h_bot - 1.27), FONT),
           '(property "Footprint" "" (at 0 0 0) %s)' % HIDE,
           '(property "Datasheet" "" (at 0 0 0) %s)' % HIDE,
           '(property "Description" "%s" (at 0 0 0) %s)' % (descr, HIDE),
           '(symbol "%s_0_1" (rectangle (start %s %s) (end %s %s) '
           '(stroke (width 0.254) (type default)) (fill (type background))))'
           % (name, f(-w), f(h_top), f(w), f(h_bot)),
           '(symbol "%s_1_1"' % name]
    pins = {}
    for side, plist in (("L", left), ("R", right)):
        for i, (num, pname, ptype) in enumerate(plist):
            y = top - i * G
            x = -(w + G) if side == "L" else (w + G)
            ang = 0 if side == "L" else 180
            out.append('(pin %s line (at %s %s %d) (length 2.54) (name "%s" %s) (number "%s" %s))'
                       % (ptype, f(x), f(y), ang, pname, FONT, num, FONT))
            pins[pname] = (x, y, side, num)
    out.append("))")
    lib_symbols[lib_id] = "\n".join(out)
    box_defs[lib_id] = dict(pins=pins, h_top=h_top, h_bot=h_bot)
    lib_pins[lib_id] = {num: (x, y) for (x, y, side, num) in pins.values()}
    return lib_id


def place_box(lib_id, ref, value, gx, gy, nets, footprint=""):
    """Прямокутний символ; nets: {назва виводу: мережа | None (не під'єднано) | 'wire' (провід — окремо)}.
    Повертає {назва виводу: (x, y)}."""
    d = box_defs[lib_id]
    x0, y0 = gx * G, gy * G
    instance(lib_id, ref, value, x0, y0, [p[3] for p in d["pins"].values()],
             (x0 - 4 * G, y0 - d["h_top"] - 1.27), (x0 - 4 * G, y0 - d["h_bot"] + 1.27), footprint=footprint)
    at = {}
    for pname, (px, py, side, num) in d["pins"].items():
        x, y = x0 + px, y0 - py
        at[pname] = (x, y)
        PINPTS.append((x, y))
        net = nets.get(pname)
        if net == "wire":
            continue
        if net is None:
            no_connect(x, y)
            continue
        if net in POWER:
            # символ живлення повернутий назовні — без вертикальних відводів через сусідні рядки
            x2 = x - G if side == "L" else x + G
            wire(x, y, x2, y)
            power(net, x2, y, side)
            continue
        x2 = x - 2 * G if side == "L" else x + 2 * G
        wire(x, y, x2, y)
        label(net, x2, y, side == "R")
    return at


def conn_nets(pins, nets):
    """Роз'єм: +3V3 — перший контакт (символ угору), GND — останній (символ униз), сигнали — мітки."""
    for i, net in enumerate(nets):
        x, y = pins[str(i + 1)]
        up_ok = i == 0 and net != "GND"                    # символ угору — лише над першим контактом
        down_ok = i == len(nets) - 1 and net == "GND"      # GND униз — лише під останнім
        if net in POWER and not (up_ok or down_ok):
            # живлення посередині роз'єму — символ повернутий убік, щоб не перетинати сусідні рядки
            wire(x, y, x - G, y)
            power(net, x - G, y, "L")
        elif net in POWER:
            wire(x, y, x - G, y)
            (gnd_at if net == "GND" else lambda a, b: pwr_at(net, a, b))(x - G, y)
        else:
            wire(x, y, x - 3 * G, y)
            label(net, x - 3 * G, y, False)


# ================================================================= символи
P = "passive"
# ESP32-S3-DevKitC-1 v1.1 (user_guide_v1.1, Espressif): ліва планка J1 — виводи 1–22, права J3 — 23–44.
# Назви виводів у символі мають бути різні — повтори 3V3/GND з крапками (як у генераторі перехідника).
DK_J1 = ["3V3", "3V3.", "RST", "GPIO4", "GPIO5", "GPIO6", "GPIO7", "GPIO15", "GPIO16", "GPIO17", "GPIO18",
         "GPIO8", "GPIO3", "GPIO46", "GPIO9", "GPIO10", "GPIO11", "GPIO12", "GPIO13", "GPIO14", "5V", "GND"]
DK_J3 = ["GND.", "TX/GPIO43", "RX/GPIO44", "GPIO1", "GPIO2", "GPIO42", "GPIO41", "GPIO40", "GPIO39", "GPIO38",
         "GPIO37", "GPIO36", "GPIO35", "GPIO0", "GPIO45", "GPIO48", "GPIO47", "GPIO21", "GPIO20", "GPIO19",
         "GND..", "GND..."]
PWR_PINS = ("3V3", "3V3.", "5V", "GND", "GND.", "GND..", "GND...")


def pin_type(n):
    return "power_out" if n == "3V3" else P if n == "3V3." else "power_in" if n in PWR_PINS else P   # 3V3 — вихід LDO плати
DEVKIT = box_symbol(
    "ESP32-S3-DevKitC-1", "U",
    [(str(i + 1), n, pin_type(n)) for i, n in enumerate(DK_J1)],
    [(str(i + 23), n, pin_type(n)) for i, n in enumerate(DK_J3)],
    7, "ESP32-S3-DevKitC-1 N16R8 у гніздах 2x22 2,54 мм, ряди 22,86 мм")

RTC = box_symbol("DS3231-module", "A",
                 [("1", "32K", P), ("2", "SQW", P), ("3", "SCL", P), ("4", "SDA", P), ("5", "VCC", P), ("6", "GND", P)],
                 [], 4, "Модуль годинника реального часу DS3231SN (ZS-042)")

AMP = box_symbol("MAX98357A-module", "A",
                 [("1", "LRC", P), ("2", "BCLK", P), ("3", "DIN", P), ("4", "GAIN", P), ("5", "SD", P),
                  ("6", "GND", P), ("7", "VIN", P)],
                 [("8", "SPK+", P), ("9", "SPK-", P)], 4,
                 "Модуль I2S-підсилювача MAX98357A; SPK+/SPK- — штирі замість клемника динаміка")

# посадкові місця: плата для виробника, ручна пайка
FP_R = "Resistor_SMD:R_0805_2012Metric_Pad1.20x1.40mm_HandSolder"
FP_C = "Capacitor_SMD:C_0805_2012Metric_Pad1.18x1.45mm_HandSolder"
FP_LED = "LED_SMD:LED_0805_2012Metric_Pad1.15x1.40mm_HandSolder"
FP_CP = "Capacitor_SMD:CP_Elec_4x5.4"
FP_OPTO = "Package_DIP:SMDIP-4_W9.53mm_Clearance8mm"     # EL817CS / PC817CS, 8 мм по поверхні
FP_TB5 = "TerminalBlock_Phoenix:TerminalBlock_Phoenix_MKDS-1,5-5-5.08_1x05_P5.08mm_Horizontal"
FP_TB3 = "TerminalBlock_Phoenix:TerminalBlock_Phoenix_MKDS-1,5-3-5.08_1x03_P5.08mm_Horizontal"
OWN = "controller-s3"


def fp_xh(n, horizontal=True):
    return ("Connector_JST:JST_XH_S%dB-XH-A_1x%02d_P2.50mm_Horizontal" if horizontal
            else "Connector_JST:JST_XH_B%dB-XH-A_1x%02d_P2.50mm_Vertical") % (n, n)


R_ = std_symbol("Device", "R")
C_ = std_symbol("Device", "C")
CP_ = std_symbol("Device", "C_Polarized")
LED_ = std_symbol("Device", "LED")
D_ = std_symbol("Device", "D")
DS_ = std_symbol("Device", "D_Schottky")
Q_ = std_symbol("Device", "Q_NMOS_GSD")
JACK_ = std_symbol("Connector", "Barrel_Jack_Switch")
XCVR_ = std_symbol("Interface_UART", "SN75LBC176D")
OPTO_ = std_symbol("Isolator", "PC817")
RELAY_ = std_symbol("Relay", "SANYOU_SRD_Form_C")
SJ3_ = std_symbol("Jumper", "SolderJumper_3_Open")
CONN = {n: std_symbol("Connector_Generic", "Conn_01x%02d" % n) for n in (2, 3, 4, 5, 8)}


def vertical(sym, ref, value, x, y, fp, top_pin, label_at=None):
    """Двовивідний символ вертикально; top_pin — номер виводу, що має бути згори."""
    for r in (0, 90, 180, 270):
        pins = {n: (x + rot(px, py, r)[0], y + rot(px, py, r)[1]) for n, (px, py) in lib_pins[sym].items()}
        other = [n for n in pins if n != top_pin][0]
        if abs(pins[top_pin][0] - pins[other][0]) < 1e-6 and pins[top_pin][1] < pins[other][1]:
            return part(sym, ref, value, x, y, fp, r=r, label_at=label_at)
    raise ValueError(ref)


def horizontal(sym, ref, value, x, y, fp, left_pin, label_at=None):
    for r in (0, 90, 180, 270):
        pins = {n: (x + rot(px, py, r)[0], y + rot(px, py, r)[1]) for n, (px, py) in lib_pins[sym].items()}
        other = [n for n in pins if n != left_pin][0]
        if abs(pins[left_pin][1] - pins[other][1]) < 1e-6 and pins[left_pin][0] < pins[other][0]:
            return part(sym, ref, value, x, y, fp, r=r, label_at=label_at)
    raise ValueError(ref)


# ============================================================ розміщення
# --- ESP32-S3-DevKitC-1 (центр аркуша): мітки до блоків. Виводи — як у прошивці controller_s3
# (mainsmonitor.h, measurement.h, kwsRS485.cpp, audio_notify.cpp, io.h); нові — L2/L3, реле, J5, резерв.
NETS_J1 = {
    "3V3": "+3V3", "3V3.": "+3V3", "RST": None,
    "GPIO4": "L3_DET", "GPIO5": "GPIO5", "GPIO6": "GPIO6", "GPIO7": "GPIO7", "GPIO15": "GPIO15", "GPIO16": "GPIO16",
    "GPIO17": "MAINS_DET", "GPIO18": "UZO_DET", "GPIO8": "I2S_LRC", "GPIO3": "I2S_BCLK", "GPIO46": None,
    "GPIO9": "L2_DET", "GPIO10": "ERR_LED", "GPIO11": "RELAY", "GPIO12": "GPIO12", "GPIO13": "GPIO13",
    "GPIO14": "GPIO14", "5V": "+5V", "GND": "GND",
}
NETS_J3 = {
    "GND.": "GND", "TX/GPIO43": None, "RX/GPIO44": None, "GPIO1": "I2S_DOUT", "GPIO2": "I2C_SDA",
    "GPIO42": "I2C_SCL", "GPIO41": "RS485_DE", "GPIO40": "RS485_TX", "GPIO39": "RS485_RX", "GPIO38": None,
    "GPIO37": None, "GPIO36": None, "GPIO35": None, "GPIO0": None, "GPIO45": None, "GPIO48": None,
    "GPIO47": "DS_DATA", "GPIO21": "STATUS_LED", "GPIO20": None, "GPIO19": None, "GND..": "GND", "GND...": "GND",
}
place_box(DEVKIT, "U1", "ESP32-S3-DevKitC-1 N16R8", 82, 56, dict(NETS_J1, **NETS_J3),
          footprint=OWN + ":ESP32-S3-DevKitC-1")
text("ESP32-S3-DevKitC-1", 74 * G, 41 * G, 1.8)
text("Виводи — як у прошивці controller_s3 (без змін): детектор мережі GPIO17, після УЗО GPIO18.\n"
     "Нові (прошивка їх поки не читає): фази L2 / L3 — GPIO9 / GPIO4, реле — GPIO11, J5 — GPIO12/13,\n"
     "резерв J6 — GPIO6/7/15/16/5/14. Не займаємо: 0, 45, 46 (стрепи), 19/20 (USB), 43/44 (консоль),\n"
     "35–37 (PSRAM), 38 і 48 (RGB-світлодіод плати).", 62 * G, 87 * G)

# --- живлення: гніздо → Шотткі → +5V
jx, jy = 14 * G, 18 * G
jp = part(JACK_, "J1", "DC 5V 5.5x2.1", jx, jy, "Connector_BarrelJack:BarrelJack_Horizontal",
          label_at=(jx - 6 * G, jy + 4 * G))
no_connect(*jp["3"])
dx = jp["1"][0] + 4 * G
dp = part(DS_, "D1", "SS34", dx, jp["1"][1], "Diode_SMD:D_SMA_Handsoldering", r=180, label_at=(dx - 2.54, jp["1"][1] - 3.5))
path(jp["1"], dp["2"])
rail_y = jp["1"][1]
x5 = dp["1"][0] + 3 * G
wire(dp["1"][0], rail_y, x5, rail_y)
pwr_at("+5V", x5, rail_y)
xc2 = x5 + 4 * G
xc3 = xc2 + 8 * G
c2 = part(CP_, "C2", "470uF 10V", xc2, rail_y + 3.81, "Capacitor_THT:CP_Radial_D8.0mm_P3.50mm")
c3 = part(C_, "C3", "100n", xc3, rail_y + 3.81, FP_C)
wire(x5, rail_y, c2["1"][0], rail_y)
wire(c2["1"][0], rail_y, c3["1"][0], rail_y)
gnd_at(*c2["2"])
gnd_at(*c3["2"])
gnd_at(*jp["2"])
pwr_flag(xc3 + 4 * G, rail_y)
wire(c3["1"][0], rail_y, xc3 + 4 * G, rail_y)
fgx, fgy = jp["2"][0] + 2 * G, jp["2"][1]
wire(jp["2"][0], jp["2"][1], fgx, fgy)
pwr_flag(fgx, fgy)
text("Живлення: зовнішній блок 5 В (≥ 1,5 А з реле), гніздо 5,5×2,1 (центр +).\n"
     "D1 — захист від переполюсування і від зворотного живлення гнізда з USB DevKitC-1.\n"
     "+3,3 В — зі стабілізатора DevKitC-1.", 6 * G, 8 * G)

# --- RS-485: SN75176B (5 В, з дільником на RX) або SP3485/MAX3485 (3,3 В, без дільника)
ux, uy = 22 * G, 52 * G
up = part(XCVR_, "U2", "SN75176B / SP3485", ux, uy, "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm",
          label_at=(ux + 2.54, uy + 13))
vcc_y = up["8"][1] - 3 * G
path(up["8"], (ux, vcc_y))
# живлення драйвера — одна з двох перемичок 0 Ом 0805 (ставиться лише одна): JP2A — +5 В (SN75176B),
# JP2B — +3,3 В (SP3485/MAX3485). Не паяна перемичка на 3 площадки: між її крайніми площадками (5 В і 3,3 В)
# лише 0,25 мм до середньої — краплю легко перелити (2026-12-14)
jpa = vertical(R_, "JP2A", "0R 5V", ux, vcc_y - 3.81, FP_R, "1", label_at=(ux + 1.5, vcc_y - 3.81))
jpb = vertical(R_, "JP2B", "0R 3V3", ux - 3 * G, vcc_y - 3.81, FP_R, "1", label_at=(ux - 3 * G - 9.0, vcc_y - 3.81))
assert abs(jpa["2"][1] - vcc_y) < 1e-6
pwr_at("+5V", *jpa["1"])
pwr_at("+3V3", *jpb["1"])
wire(jpb["2"][0], vcc_y, ux, vcc_y)
c1 = part(C_, "C1", "100n", ux + 4 * G, vcc_y + 3.81, FP_C)
wire(ux, vcc_y, c1["1"][0], vcc_y)
wire(c1["1"][0], vcc_y, c1["1"][0], vcc_y - G)
pwr_flag(c1["1"][0], vcc_y - G)          # живлення через перемичку 0 Ом — ERC її не бачить
gnd_at(*c1["2"])
gnd_at(*up["5"])
for n in ("3", "2"):
    x, y = up[n]
    wire(x, y, x - 2 * G, y)
    label("RS485_DE", x - 2 * G, y, False)
x, y = up["4"]
wire(x, y, x - 2 * G, y)
label("RS485_TX", x - 2 * G, y, False)
# R → R3 → вузол RX → R4 → GND
x, y = up["1"]
r3 = part(R_, "R3", "10k / 0R", x - G - 3.81, y, FP_R, r=90, label_at=(x - G + 0.6, y + 4.0))
near, far = (r3["2"], r3["1"]) if r3["2"][0] > r3["1"][0] else (r3["1"], r3["2"])
wire(x, y, near[0], y)
nx = far[0] - G
wire(far[0], y, nx, y)
r4 = part(R_, "R4", "20k / DNP", nx, y + 3.81 + G, FP_R, label_at=(nx - 10.5, y + 3.81 + G))
wire(nx, y, nx, r4["1"][1])
gnd_at(*r4["2"])
wire(nx, y, nx - 2 * G, y)
label("RS485_RX", nx - 2 * G, y, False)
bx, by = up["7"]
ax_, ay = up["6"]
xj = bx + 3 * G
top = by - 11 * G
xt = bx + 7 * G
xk = bx + 16 * G
j2 = part(CONN[2], "J2", "RS-485 B/A", xk + 5.08, by, fp_xh(2), label_at=(xk + 7, by - 2))
path((bx, by), (xj, by), (xj, top), (xk - G, top), (xk - G, by), j2["1"])
path((ax_, ay), j2["2"])
r5 = part(R_, "R5", "120", xt, top + G + 3.81, FP_R)
path((xt, top), r5["1"])
jp1 = part(CONN[2], "JP1", "TERM", xt + 5.08, r5["2"][1] + G, "Connector_PinHeader_2.54mm:PinHeader_1x02_P2.54mm_Vertical",
           label_at=(xt + 7.5, r5["2"][1] + G))
path(r5["2"], jp1["1"])
path(jp1["2"], (xt, ay))
text("RS-485 / Modbus (лічильники KWS)", 6 * G, 30 * G, 1.8)
text("U2 — на вибір, розпіновка однакова:\n"
     "  SN75176B: JP2A 0 Ом (+5 В), R3 10k, R4 20k (дільник 5 В → 3,3 В на RX);\n"
     "  SP3485 / MAX3485: JP2B 0 Ом (+3,3 В), R3 — 0 Ом, R4 не ставити. Обидві JP2 — ніколи.\n"
     "JP1 — термінатор 120 Ом: перемичку ставити, лише якщо контролер на кінці лінії.", 6 * G, 70 * G)

# --- DS18B20: XH-3 + підтяжка
kx, ky = 30 * G, 90 * G
j3 = part(CONN[3], "J3", "DS18B20", kx, ky, fp_xh(3), label_at=(kx + 2, ky - 4.5))
x1, y1 = j3["1"]
wire(x1, y1, x1 - G, y1)
pwr_at("+3V3", x1 - G, y1)
x2, y2 = j3["2"]
rx_ = x2 - 5 * G
r1 = part(R_, "R1", "4.7k", rx_, y2 - 3.81, FP_R)
pwr_at("+3V3", *r1["1"])
wire(x2, y2, rx_, y2)
wire(rx_, y2, rx_ - 3 * G, y2)
label("DS_DATA", rx_ - 3 * G, y2, False)
x3, y3 = j3["3"]
wire(x3, y3, x3 - G, y3)
gnd_at(x3 - G, y3)
text("DS18B20, 1-Wire: 1 — +3,3 В, 2 — дані, 3 — GND", 6 * G, 83 * G, 1.8)


# --- світлодіоди стану й помилки: 3 мм на торці 2, видно крізь отвори в панелі
def led_block(net, dref, rref, title, ex, ey):
    label(net, ex - 2 * G, ey, False)
    d = part(LED_, dref, title, ex + 3.81, ey, "LED_THT:LED_D3.0mm", r=180, label_at=(ex + 2.5, ey - 5.5))
    wire(ex - 2 * G, ey, d["2"][0], ey)
    r = part(R_, rref, "330", d["1"][0] + G + 3.81, ey, FP_R, r=90, label_at=(d["1"][0] + G + 1.5, ey + 2.6))
    lo, hi = sorted([r["1"], r["2"]])
    path(d["1"], lo)
    gnd_at(*hi)


led_block("STATUS_LED", "D3", "R6", "Status LED", 22 * G, 101 * G)
led_block("ERR_LED", "D2", "R2", "Error LED", 22 * G, 107 * G)
text("Світлодіоди стану (GPIO21) і помилки Wi-Fi (GPIO10)", 6 * G, 96 * G, 1.8)

# --- права колонка: модулі
place_box(RTC, "A1", "DS3231 RTC", 130, 18, {"32K": None, "SQW": None,
                                             "SCL": "I2C_SCL", "SDA": "I2C_SDA", "VCC": "+3V3", "GND": "GND"},
          footprint=OWN + ":DS3231_Module_ZS-042")
j4 = part(CONN[4], "J4", "I2C", 152 * G, 18 * G, fp_xh(4), label_at=(152 * G + 2, 18 * G - 6.5))
conn_nets(j4, ("+3V3", "I2C_SDA", "I2C_SCL", "GND"))
text("Годинник реального часу та зовнішня шина I2C\n(підтяжки SDA/SCL — на модулі RTC)", 118 * G, 9 * G, 1.8)

amp = place_box(AMP, "A2", "MAX98357A I2S", 130, 40, {
    "LRC": "I2S_LRC", "BCLK": "I2S_BCLK", "DIN": "I2S_DOUT", "GAIN": None, "SD": None, "GND": "GND", "VIN": "+5V",
    "SPK+": "wire", "SPK-": "wire",
}, footprint=OWN + ":MAX98357A_Module")
j7 = part(CONN[2], "J7", "Speaker 8R", amp["SPK+"][0] + 6 * G + 5.08, amp["SPK+"][1], fp_xh(2),
          label_at=(amp["SPK+"][0] + 6 * G + 7, amp["SPK+"][1] - 3))
path(amp["SPK+"], j7["1"])
path(amp["SPK-"], j7["2"])
text("Аудіо, I2S. J7 — на торці 2: зовнішній динамік 4–8 Ом", 118 * G, 31 * G, 1.8)

# --- зовнішні GPIO: J5 — на торці 2 (XH-5), J6 — резерв усередині (XH-8)
j5 = part(CONN[5], "J5", "GPIO", 62 * G, 100 * G, fp_xh(5), label_at=(62 * G + 2, 100 * G - 6.5))
conn_nets(j5, ("+3V3", "GPIO12", "GPIO13", "+5V", "GND"))
j6 = part(CONN[8], "J6", "GPIO IN", 92 * G, 100 * G, fp_xh(8, False), label_at=(92 * G + 2, 100 * G - 11.5))
conn_nets(j6, ("+3V3", "GPIO6", "GPIO7", "GPIO15", "GPIO16", "GPIO5", "GPIO14", "GND"))
text("Зовнішні GPIO: J5 — на торці 2, J6 — резерв усередині.\n"
     "Підтяжки — внутрішні ESP32-S3 (у прошивці).", 56 * G, 91 * G, 1.8)

# --- реле сухих контактів: GPIO11 → 2N7002 → котушка 5 В; NO/COM/NC — на клемник торця 1
kx, ky = 152 * G, 76 * G
k1 = part(RELAY_, "K1", "SRD-05VDC-SL-C", kx, ky, "Relay_THT:Relay_SPDT_SANYOU_SRD_Series_Form_C",
          label_at=(kx + 9, ky + 15))
coil_top, coil_bot = k1["5"], k1["2"]
# +5 В на котушку — через R10 (0 Ом): коло котушки на платі розведене вручну поруч із контактами реле
# (зазор котушка–контакти — як у самого реле), R10 стоїть уже за 6 мм від них
r10 = vertical(R_, "R10", "0R", coil_top[0], coil_top[1] - 6.35, FP_R, "2", label_at=(coil_top[0] - 7.5, coil_top[1] - 6.35))
path(coil_top, r10["1"])
pwr_at("+5V", *r10["2"])
# діод на котушці
d4 = vertical(D_, "D4", "1N4148W", kx - 12.7, ky, "Diode_SMD:D_SOD-123", "1", label_at=(kx - 22, ky - 12.5))
path(coil_top, (kx - 12.7, coil_top[1]), d4["1"])
path(d4["2"], (kx - 12.7, coil_bot[1]), coil_bot)
# ключ
qx, qy = coil_bot[0] - 2.54, coil_bot[1] + 10.16
q1 = part(Q_, "Q1", "2N7002", qx, qy, "Package_TO_SOT_SMD:SOT-23_Handsoldering", label_at=(qx + 4.5, qy + 1))
assert abs(q1["3"][0] - coil_bot[0]) < 1e-6
path(coil_bot, q1["3"])
gnd_at(*q1["2"])
gx_, gy_ = q1["1"]
r8 = vertical(R_, "R8", "100k", gx_ - 2.54, gy_ + 6.35, FP_R, "1", label_at=(gx_ - 1.5, gy_ + 6.35))
path((gx_, gy_), (gx_ - 2.54, gy_), r8["1"])
gnd_at(*r8["2"])
r7 = horizontal(R_, "R7", "1k", gx_ - 8.89, gy_, FP_R, "1", label_at=(gx_ - 12.0, gy_ - 3.0))
path(r7["2"], (gx_ - 2.54, gy_))
# індикатор реле: GPIO11 → R9 → D5 → GND (з боку керування — не поруч із контактами)
nx_ = r7["1"][0] - 2 * G
wire(r7["1"][0], gy_, nx_, gy_)
r9 = vertical(R_, "R9", "1k", nx_, gy_ + 6.35, FP_R, "1", label_at=(nx_ + 1.5, gy_ + 6.35))
d5 = vertical(LED_, "D5", "LED", nx_, gy_ + 16.51, FP_LED, "2", label_at=(nx_ + 3.5, gy_ + 16.51))
path((nx_, gy_), r9["1"])
path(r9["2"], d5["2"])
gnd_at(*d5["1"])
wire(nx_, gy_, nx_ - 2 * G, gy_)
label("RELAY", nx_ - 2 * G, gy_, False)
# контакти → J9 (NO, COM, NC; на схемі — догори дриґом, щоб NC був згори)
j9 = part(CONN[3], "J9", "RELAY NO/COM/NC", kx + 25.4, ky, FP_TB3, mirror="x", label_at=(kx + 27.5, ky - 6))
assert j9["3"][1] < j9["1"][1]
nc, no, com = k1["4"], k1["3"], k1["1"]
path(nc, (nc[0], ky - 12.7), (kx + 17.78, ky - 12.7), (kx + 17.78, j9["3"][1]), j9["3"])
path(no, (no[0], ky - 10.16), (kx + 15.24, ky - 10.16), (kx + 15.24, j9["1"][1]), j9["1"])
path(com, (com[0], ky + 10.16), (kx + 12.7, ky + 10.16), (kx + 12.7, j9["2"][1]), j9["2"])
text("Реле сухих контактів: 10 А 250 В~ / 30 В=. Контакти гальванічно відділені від решти плати\n"
     "(проміжки ≥ 6 мм, як у мережевої частини) — можна комутувати 230 В. Котушка 5 В ~72 мА.\n"
     "NC/NO — за даташитом Sanyou SRD (вид знизу): NC — площадка 4, NO — 3.", 118 * G, 64 * G, 1.8)


# --- детектори 230 В: 4 канали на оптопарах (hardware/mains_detector), спільна N
def channel(n, yl, out_net, x_in, title):
    """L → R×1..R×4 → світлодіод оптопари → N; індикатор зустрічно-паралельно; колектор → OUT + електроліт."""
    yn = yl + 4 * G
    X0 = 30 * G
    wire(x_in, yl, X0 - 3.81, yl)
    prev = (X0 - 3.81, yl)
    for i in range(4):
        xs = X0 + i * 10.16
        r = horizontal(R_, "R%d%d" % (n, i + 1), "120k", xs, yl, FP_R, "1", label_at=(xs - 3.0, yl - 5.08))
        wire(prev[0], prev[1], r["1"][0], r["1"][1])
        prev = r["2"]
    xo = X0 + 58.42
    u = part(OPTO_, "U%d" % (n + 2), "EL817C", xo, yl + G, FP_OPTO, label_at=(xo - 5.0, yl - 5.08))
    wire(prev[0], prev[1], u["1"][0], u["1"][1])
    xd = X0 + 43.18
    d = vertical(LED_, "D%d1" % n, "LED", xd, yl + 2 * G, FP_LED, "1", label_at=(xd - 9.5, yl + 2 * G))
    wire(xd, yl, d["1"][0], d["1"][1])
    wire(d["2"][0], d["2"][1], xd, yn)
    path((xd - 2 * G, yn), (u["2"][0], yn))
    wire(u["2"][0], u["2"][1], u["2"][0], yn)
    label("MAINS_N", xd - 2 * G, yn, False)
    xc = X0 + 76.2
    xl = X0 + 86.36
    wire(u["4"][0], u["4"][1], xl, yl)
    c = part(CP_, "C%d1" % n, "10u 16V", xc, yl + 1.5 * G, FP_CP, label_at=(xc + 2.54, yl + 1.5 * G))
    junction(xc, yl)
    gnd_at(*c["2"])
    gnd_at(*u["3"], stub=2 * G)
    label(out_net, xl, yl, True)
    text(title, X0, yl - 8.9, 1.5)


yl1 = 117 * G
jt = part(CONN[5], "J8", "230V N/L1/L2/L3/RCD", 10 * G, yl1 + 2.54, FP_TB5, mirror="y",
          label_at=(11 * G, yl1 - 8))
assert abs(jt["2"][1] - yl1) < 1e-6 and jt["1"][0] > 10 * G
# N — мітка (спільна для 4 каналів), L — провідниками
wire(jt["1"][0], jt["1"][1], jt["1"][0] + G, jt["1"][1])
label("MAINS_N", jt["1"][0] + G, jt["1"][1], True)
CH = [("2", "MAINS_DET", "Канал 1 — L1 (до УЗО) → GPIO17"), ("3", "L2_DET", "Канал 2 — L2 → GPIO9"),
      ("4", "L3_DET", "Канал 3 — L3 → GPIO4"), ("5", "UZO_DET", "Канал 4 — після УЗО → GPIO18")]
for i, (pin, net, title) in enumerate(CH):
    yl = yl1 + i * 11 * G
    px, py = jt[pin]
    if i == 0:
        channel(1, yl, net, px, title)
        continue
    xcol = px + (5 - i) * G          # колонки: що вищий контакт, то правіше — без перетинів
    path((px, py), (xcol, py), (xcol, yl))
    channel(i + 1, yl, net, xcol, title)
text("Детектори 230 В (4 канали). Вихід: LOW — напруга є (прошивка: INPUT_PULLUP, антидребезг 2 с).\n"
     "R×4 = 480 к: ~0,5 мА, ~28 мВт на резистор 0805; чотири послідовно — робоча напруга 0805 ≤ 150 В.\n"
     "D×1 зустрічно-паралельно світлодіоду оптопари; C×1 тримає вихід у LOW між імпульсами 50 Гц.\n"
     "EL817C = PC817C (DIP-4 / SMD «S», 8 мм по поверхні); під оптопарами — проріз у платі.\n"
     "Ліва частина (J8, R, D×1, вхід U3–U6) — ПІД НАПРУГОЮ МЕРЕЖІ. Канал, що не потрібен, можна не запаювати.",
     100 * G, 113 * G, 1.5)

# ================================================================== запис
finalize_wires()
sch = ['(kicad_sch (version 20231120) (generator "eeschema") (generator_version "8.0")',
       '(uuid "%s")' % ROOT,
       '(paper "A2")',
       '(title_block (title "Domovyk — контролер на ESP32-S3") (date "2026-12-13") (rev "1")'
       ' (company "Domovyk / Cloudless") (comment 1 "Згенеровано: hardware/gen_controller_s3_sch.py")'
       ' (comment 2 "Плата під корпус D150A (92×148×36), прошивка controller_s3"))',
       "(lib_symbols", "\n".join(lib_symbols.values()), ")",
       "\n".join(items),
       '(sheet_instances (path "/" (page "1"))))']

os.makedirs(OUT_DIR, exist_ok=True)
io.open(os.path.join(OUT_DIR, PROJECT + ".kicad_sch"), "w", encoding="utf-8", newline="\n").write("\n".join(sch) + "\n")
own = [v for kk, v in lib_symbols.items() if kk.startswith("Cloudless:")]
io.open(os.path.join(OUT_DIR, "Cloudless.kicad_sym"), "w", encoding="utf-8", newline="\n").write(
    '(kicad_symbol_lib (version 20231120) (generator "kicad_symbol_editor") (generator_version "8.0")\n'
    + "\n".join(own).replace('(symbol "Cloudless:', '(symbol "') + "\n)\n")
io.open(os.path.join(OUT_DIR, "sym-lib-table"), "w", encoding="utf-8", newline="\n").write(
    '(sym_lib_table\n  (version 7)\n  (lib (name "Cloudless")(type "KiCad")'
    '(uri "${KIPRJMOD}/Cloudless.kicad_sym")(options "")(descr "Символи проєкту"))\n)\n')
pro = os.path.join(OUT_DIR, PROJECT + ".kicad_pro")
if not os.path.exists(pro):
    io.open(pro, "w", encoding="utf-8", newline="\n").write('{\n  "meta": {\n    "filename": "%s.kicad_pro",\n    "version": 1\n  }\n}\n' % PROJECT)
print("OK", len(items), "елементів")
