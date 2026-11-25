# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov
"""Генерує hardware/controller/controller.kicad_sch (KiCad 8) з опису нижче.

Запуск:  python hardware/gen_controller_sch.py
Функціональні блоки (живлення, RS-485, DS18B20, підтяжки, світлодіод, динамік) з'єднані
провідниками; мітки мереж — лише між ESP32 і модулями/блоками. Повторний запуск
перезаписує ручні правки схеми.
"""
import io
import os
import random
import re
import uuid

KICAD_SYMBOLS = r"C:\Program Files\KiCad\8.0\share\kicad\symbols"
OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "controller")
PROJECT = "controller"

G = 2.54
rnd = random.Random(20261102)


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
             val_hide=False):
    a = r if r in (90, 270) else 0   # кут властивості компенсує поворот символу — текст горизонтальний
    out = ['(symbol (lib_id "%s") (at %s %s %d) (unit 1) (exclude_from_sim no) (in_bom yes) (on_board yes) (dnp no) (uuid "%s")'
           % (lib_id, f(x), f(y), r, uid()),
           '(property "Reference" "%s" (at %s %s %d) %s)' % (ref, f(ref_at[0]), f(ref_at[1]), a, HIDE if hide_ref else LEFT),
           '(property "Value" "%s" (at %s %s %d) %s)' % (value, f(val_at[0]), f(val_at[1]), a, HIDE if val_hide else LEFT),
           '(property "Footprint" "%s" (at %s %s 0) %s)' % (footprint, f(x), f(y), HIDE),
           '(property "Datasheet" "" (at %s %s 0) %s)' % (f(x), f(y), HIDE)]
    for n in pin_numbers:
        out.append('(pin "%s" (uuid "%s"))' % (n, uid()))
    out.append('(instances (project "%s" (path "/%s" (reference "%s") (unit 1)))))' % (PROJECT, ROOT, ref))
    items.append("\n".join(out))


LEFT = "(effects (font (size 1.27 1.27)) (justify left))"


def part(lib_id, ref, value, x, y, footprint, r=0, label_at=None):
    """Ставить символ; повертає {номер виводу: (x, y)} на аркуші. Підписи — праворуч від тіла."""
    pins = {n: (x + rot(px, py, r)[0], y + rot(px, py, r)[1]) for n, (px, py) in lib_pins[lib_id].items()}
    PINPTS.extend(pins.values())
    lx, ly = label_at if label_at else (x + 2.54, y)
    instance(lib_id, ref, value, x, y, list(lib_pins[lib_id].keys()), (lx, ly - 1.27), (lx, ly + 1.27),
             footprint=footprint, r=r)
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
DEVKIT = box_symbol(
    "ESP32-DevKit-30pin", "U",
    [("1", "EN", P), ("2", "VP/GPIO36", P), ("3", "VN/GPIO39", P), ("4", "GPIO34", P), ("5", "GPIO35", P),
     ("6", "GPIO32", P), ("7", "GPIO33", P), ("8", "GPIO25", P), ("9", "GPIO26", P), ("10", "GPIO27", P),
     ("11", "GPIO14", P), ("12", "GPIO12", P), ("13", "GPIO13", P), ("14", "GND", "power_in"), ("15", "VIN", "power_in")],
    [("30", "GPIO23", P), ("29", "GPIO22", P), ("28", "TX0/GPIO1", P), ("27", "RX0/GPIO3", P), ("26", "GPIO21", P),
     ("25", "GPIO19", P), ("24", "GPIO18", P), ("23", "GPIO5", P), ("22", "TX2/GPIO17", P), ("21", "RX2/GPIO16", P),
     ("20", "GPIO4", P), ("19", "GPIO2", P), ("18", "GPIO15", P), ("17", "GND.", "power_in"), ("16", "3V3", "power_out")],
    7, "ESP32-WROOM-32 DevKit, 30 pin, Type-C")

RTC = box_symbol("DS3231-module", "A",
                 [("1", "32K", P), ("2", "SQW", P), ("3", "SCL", P), ("4", "SDA", P), ("5", "VCC", P), ("6", "GND", P)],
                 [], 4, "Модуль годинника реального часу DS3231SN (ZS-042)")

AMP = box_symbol("MAX98357A-module", "A",
                 [("1", "LRC", P), ("2", "BCLK", P), ("3", "DIN", P), ("4", "GAIN", P), ("5", "SD", P),
                  ("6", "GND", P), ("7", "VIN", P)],
                 [("8", "SPK+", P), ("9", "SPK-", P)], 4,
                 "Модуль I2S-підсилювача MAX98357A; SPK+/SPK- — штирі замість клемника динаміка")

SDMOD = box_symbol("MicroSD-module-HW-125", "A",
                   [("1", "GND", P), ("2", "VCC", P), ("3", "MISO", P), ("4", "MOSI", P), ("5", "SCK", P), ("6", "CS", P)],
                   [], 4, "Модуль microSD HW-125: живлення 5 В, стабілізатор 3,3 В і буфер рівнів на модулі")

DET = box_symbol("AC-detector-220V", "A",
                 [("1", "VCC", P), ("2", "OUT", P), ("3", "GND", P)], [], 4,
                 "Модуль детектора 220 В на оптопарі EL817; штирі замість 3-контактного клемника")

# посадкові місця
FP_R = "Resistor_SMD:R_1206_3216Metric_Pad1.30x1.75mm_HandSolder"   # 1206 — під фрезеровану плату
FP_C = "Capacitor_SMD:C_1206_3216Metric_Pad1.33x1.80mm_HandSolder"


def fp_xh(n, horizontal=True):
    return ("Connector_JST:JST_XH_S%dB-XH-A_1x%02d_P2.50mm_Horizontal" if horizontal
            else "Connector_JST:JST_XH_B%dB-XH-A_1x%02d_P2.50mm_Vertical") % (n, n)


R_ = std_symbol("Device", "R")
C_ = std_symbol("Device", "C")
CP_ = std_symbol("Device", "C_Polarized")
LED_ = std_symbol("Device", "LED")
DS_ = std_symbol("Device", "D_Schottky")
JACK_ = std_symbol("Connector", "Barrel_Jack_Switch")
XCVR_ = std_symbol("Interface_UART", "SN75LBC176D")
CONN = {n: std_symbol("Connector_Generic", "Conn_01x%02d" % n) for n in (2, 3, 4, 5, 6)}

# ============================================================ розміщення
# --- ESP32 (центр аркуша): мітки до блоків
place_box(DEVKIT, "U1", "ESP32 DevKit 30 pin", 82, 56, {
    # Призначення пінів — як у прошивці (sd_manager.h, kwsRS485.cpp, audio_notify.cpp, mainsmonitor.h, io.h)
    "VP/GPIO36": "GPIO36", "VN/GPIO39": "GPIO39", "GPIO34": "GPIO34", "GPIO35": "GPIO35",
    "GPIO32": "MAINS_DET", "GPIO33": "UZO_DET",
    "GPIO25": "I2S_LRC", "GPIO26": "I2S_BCLK", "GPIO22": "I2S_DOUT",
    "GPIO27": "SD_MISO", "GPIO14": "SD_SCK", "GPIO13": "SD_MOSI", "GPIO15": "SD_CS",
    "GPIO12": "ERR_LED",
    "GPIO21": "I2C_SDA", "GPIO19": "I2C_SCL",
    "GPIO18": "GPIO18", "GPIO23": "GPIO23",
    "GPIO5": "RS485_DE", "TX2/GPIO17": "RS485_TX", "RX2/GPIO16": "RS485_RX",
    "GPIO4": "DS_DATA", "GPIO2": None,
    "GND": "GND", "GND.": "GND", "VIN": "+5V", "3V3": "+3V3",
}, footprint="controller:ESP32_DevKit_30pin")
text("ESP32 DevKit", 72 * G, 34 * G, 1.8)
text("GPIO2 — вбудований світлодіод плати (Status LED).\nEN, TX0, RX0 — лише через USB DevKit.", 70 * G, 78 * G)

# --- живлення: гніздо → Шотткі → +5V
jx, jy = 14 * G, 18 * G
jp = part(JACK_, "J1", "DC 5V 5.5x2.1", jx, jy, "Connector_BarrelJack:BarrelJack_Horizontal",
          label_at=(jx - 6 * G, jy + 4 * G))
no_connect(*jp["3"])
dx = jp["1"][0] + 4 * G
dp = part(DS_, "D1", "SS34", dx, jp["1"][1], "Diode_SMD:D_SMA", r=180, label_at=(dx - 2.54, jp["1"][1] - 3.5))
path(jp["1"], dp["2"])
rail_y = jp["1"][1]
x5 = dp["1"][0] + 3 * G
wire(dp["1"][0], rail_y, x5, rail_y)
pwr_at("+5V", x5, rail_y)
junction(x5, rail_y)
xc2 = x5 + 4 * G
xc3 = xc2 + 8 * G
c2 = part(CP_, "C2", "470uF 10V", xc2, rail_y + 3.81, "Capacitor_THT:CP_Radial_D8.0mm_P3.50mm")
c3 = part(C_, "C3", "100n", xc3, rail_y + 3.81, FP_C)
wire(x5, rail_y, c2["1"][0], rail_y)
wire(c2["1"][0], rail_y, c3["1"][0], rail_y)
junction(c2["1"][0], rail_y)
gnd_at(*c2["2"])
gnd_at(*c3["2"])
gnd_at(*jp["2"])
pwr_flag(xc3 + 4 * G, rail_y)
wire(c3["1"][0], rail_y, xc3 + 4 * G, rail_y)
junction(c3["1"][0], rail_y)
fgx, fgy = jp["2"][0] + 2 * G, jp["2"][1]
wire(jp["2"][0], jp["2"][1], fgx, fgy)
junction(jp["2"][0], jp["2"][1])
pwr_flag(fgx, fgy)
text("Живлення: зовнішній блок 5 В, гніздо 5,5×2,1 (центр +).\n"
     "D1 — захист від переполюсування і від зворотного живлення гнізда з USB DevKit.\n"
     "C2 — запас на піки Wi-Fi і підсилювача.", 6 * G, 8 * G)

# --- RS-485: SN75176B (5 В), дільник на RX, термінатор через перемичку
ux, uy = 22 * G, 52 * G
up = part(XCVR_, "U2", "SN75176B", ux, uy, "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm",
          label_at=(ux + 2.54, uy + 13))
# VCC + розв'язка
vcc_y = up["8"][1] - 3 * G
path(up["8"], (ux, vcc_y))
power("+5V", ux, vcc_y)
c1 = part(C_, "C1", "100n", ux + 4 * G, vcc_y + 3.81, FP_C)
wire(ux, vcc_y, c1["1"][0], vcc_y)
junction(ux, vcc_y)
gnd_at(*c1["2"])
gnd_at(*up["5"])
# DE і ~RE — один вивід ESP
for n in ("3", "2"):
    x, y = up[n]
    wire(x, y, x - 2 * G, y)
    label("RS485_DE", x - 2 * G, y, False)
# D
x, y = up["4"]
wire(x, y, x - 2 * G, y)
label("RS485_TX", x - 2 * G, y, False)
# R → R3 → вузол RX → R4 → GND (5 В → 3,3 В)
x, y = up["1"]
r3 = part(R_, "R3", "10k", x - G - 3.81, y, FP_R, r=90, label_at=(x - G - 6, y + 2.6))
wire(x, y, r3["2"][0], y) if r3["2"][0] > r3["1"][0] else wire(x, y, r3["1"][0], y)
near, far = (r3["2"], r3["1"]) if r3["2"][0] > r3["1"][0] else (r3["1"], r3["2"])
nx = far[0] - G
wire(far[0], y, nx, y)
r4 = part(R_, "R4", "20k", nx, y + 3.81 + G, FP_R, label_at=(nx - 6.5, y + 3.81 + G))
wire(nx, y, nx, r4["1"][1])
gnd_at(*r4["2"])
wire(nx, y, nx - 2 * G, y)
junction(nx, y)
label("RS485_RX", nx - 2 * G, y, False)
# лінія: B — підйом над мікросхемою, щоб термінатор став між B і A без перетинів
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
junction(xt, top)
jp1 = part(CONN[2], "JP1", "TERM", xt + 5.08, r5["2"][1] + G, "Connector_PinHeader_2.54mm:PinHeader_1x02_P2.54mm_Vertical",
           label_at=(xt + 7.5, r5["2"][1] + G))
path(r5["2"], jp1["1"])
path(jp1["2"], (xt, ay))
junction(xt, ay)
text("RS-485 / Modbus (лічильники KWS)", 6 * G, 30 * G, 1.8)
text("R3/R4 — дільник 5 В → 3,3 В на RX (вихід R SN75176B має рівень 5 В).\n"
     "JP1 — термінатор 120 Ом: перемичку ставити, лише якщо контролер на кінці лінії.", 6 * G, 70 * G)

# --- DS18B20: XH-3 + підтяжка
kx, ky = 30 * G, 88 * G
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
junction(rx_, y2)
label("DS_DATA", rx_ - 3 * G, y2, False)
x3, y3 = j3["3"]
wire(x3, y3, x3 - G, y3)
gnd_at(x3 - G, y3)
text("DS18B20, 1-Wire: 1 — +3,3 В, 2 — дані, 3 — GND", 6 * G, 80 * G, 1.8)

# --- світлодіод помилки: на краю плати, видно крізь отвір у торці
ex, ey = 22 * G, 104 * G
label("ERR_LED", ex - 2 * G, ey, False)
# резистор — з боку GND: на фрезерованій платі SMD-площадку GND легше вивести на заливку, ніж THT-катод
d2 = part(LED_, "D2", "Error LED", ex + 3.81, ey, "LED_THT:LED_D3.0mm", r=180, label_at=(ex + 2.5, ey - 5.5))
wire(ex - 2 * G, ey, d2["2"][0], ey)
r2 = part(R_, "R2", "330", d2["1"][0] + G + 3.81, ey, FP_R, r=90, label_at=(d2["1"][0] + G + 1.5, ey + 2.6))
lo, hi = sorted([r2["1"], r2["2"]])
path(d2["1"], lo)
gnd_at(*hi)
text("Світлодіод помилки Wi-Fi", 6 * G, 100 * G, 1.8)
text("D2 — 3 мм за роз'ємами J2/J3, на довгих ніжках над ними: світить крізь отвір у торці", 6 * G, 110 * G)

# --- права колонка: модулі
place_box(SDMOD, "A5", "microSD HW-125", 130, 18, {
    "GND": "GND", "VCC": "+5V", "MISO": "SD_MISO", "MOSI": "SD_MOSI", "SCK": "SD_SCK", "CS": "SD_CS",
}, footprint="controller:MicroSD_Module_HW-125")
text("SD-картка, SPI (модуль HW-125, живлення 5 В)", 118 * G, 10 * G, 1.8)

place_box(RTC, "A1", "DS3231 RTC", 130, 38, {"32K": None, "SQW": None,
                                             "SCL": "I2C_SCL", "SDA": "I2C_SDA", "VCC": "+3V3", "GND": "GND"},
          footprint="controller:DS3231_Module_ZS-042")
j4 = part(CONN[4], "J4", "I2C", 152 * G, 38 * G, fp_xh(4), label_at=(152 * G + 2, 38 * G - 6.5))
conn_nets(j4, ("+3V3", "I2C_SDA", "I2C_SCL", "GND"))
text("Годинник реального часу та зовнішня шина I2C\n(підтяжки SDA/SCL — на модулі RTC)", 118 * G, 29 * G, 1.8)

amp = place_box(AMP, "A2", "MAX98357A I2S", 130, 60, {
    "LRC": "I2S_LRC", "BCLK": "I2S_BCLK", "DIN": "I2S_DOUT", "GAIN": None, "SD": None, "GND": "GND", "VIN": "+5V",
    "SPK+": "wire", "SPK-": "wire",
}, footprint="controller:MAX98357A_Module")
j7 = part(CONN[2], "J7", "Speaker 8R", amp["SPK+"][0] + 6 * G + 5.08, amp["SPK+"][1], fp_xh(2, False),
          label_at=(amp["SPK+"][0] + 6 * G + 7, amp["SPK+"][1] - 3))
path(amp["SPK+"], j7["1"])
path(amp["SPK-"], j7["2"])
text("Аудіо, I2S. Динамік 8 Ом 0,25 Вт — на корпусі, дротами до J7", 118 * G, 50 * G, 1.8)

place_box(DET, "A3", "Детектор: мережа (до УЗО)", 130, 80, {"VCC": "+3V3", "OUT": "MAINS_DET", "GND": "GND"},
          footprint="controller:AC_Detector_Module")
place_box(DET, "A4", "Детектор: після УЗО", 130, 92, {"VCC": "+3V3", "OUT": "UZO_DET", "GND": "GND"},
          footprint="controller:AC_Detector_Module")
text("Детектори 220 В — модулі EL817 на штирях,\nклемники AC виходять у торець корпусу.\n"
     "OUT = 0, коли 220 В є; підтяжка 47 к — на модулі.", 118 * G, 71 * G, 1.8)

# --- зовнішні GPIO: J5 — на торці (XH-5), J6 — резервні входи всередині (XH-6)
j5 = part(CONN[5], "J5", "GPIO", 62 * G, 100 * G, fp_xh(5), label_at=(62 * G + 2, 100 * G - 6.5))
conn_nets(j5, ("+3V3", "GPIO18", "GPIO23", "+5V", "GND"))
j6 = part(CONN[6], "J6", "GPIO IN", 92 * G, 100 * G, fp_xh(6, False), label_at=(92 * G + 2, 100 * G - 9))
conn_nets(j6, ("+3V3", "GPIO34", "GPIO35", "GPIO36", "GPIO39", "GND"))
# підтяжки входів 34/35/36/39 (у GPIO 34–39 внутрішніх немає)
for i, net in enumerate(("GPIO34", "GPIO35", "GPIO36", "GPIO39")):
    px = 99 * G + i * 4 * G
    rr = part(R_, "R%d" % (6 + i), "10k", px, 96 * G, FP_R, label_at=(px + 1.5, 96 * G))
    pwr_at("+3V3", *rr["1"])
    wire(rr["2"][0], rr["2"][1], rr["2"][0], rr["2"][1] + G)
    label(net, rr["2"][0], rr["2"][1] + G, True)
text("Зовнішні GPIO: J5 — на торці, J6 — резервний усередині.\nGPIO34–39 — лише входи, R6–R9 — підтяжки (ставити за потреби)", 56 * G, 88 * G, 1.8)

# ================================================================== запис
finalize_wires()
sch = ['(kicad_sch (version 20231120) (generator "eeschema") (generator_version "8.0")',
       '(uuid "%s")' % ROOT,
       '(paper "A3")',
       '(title_block (title "SmartHome (Cloudless) — основний контролер") (date "2026-11-02") (rev "3")'
       ' (company "Cloudless") (comment 1 "Згенеровано: hardware/gen_controller_sch.py")'
       ' (comment 2 "Плата під корпус D150A (92×148×36)"))',
       "(lib_symbols", "\n".join(lib_symbols.values()), ")",
       "\n".join(items),
       '(sheet_instances (path "/" (page "1"))))']

os.makedirs(OUT_DIR, exist_ok=True)
io.open(os.path.join(OUT_DIR, PROJECT + ".kicad_sch"), "w", encoding="utf-8", newline="\n").write("\n".join(sch) + "\n")
# бібліотека власних символів проєкту — щоб KiCad міг їх редагувати й оновлювати
own = [v for k, v in lib_symbols.items() if k.startswith("Cloudless:")]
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
