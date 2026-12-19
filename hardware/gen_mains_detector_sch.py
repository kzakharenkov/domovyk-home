# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Генерує hardware/mains_detector/mains_detector.kicad_sch (KiCad 8) — детектор 230 В на оптопарі, 2 канали.

Запуск:  python hardware/gen_mains_detector_sch.py
Допоміжні функції — як у gen_test_sch.py. Повторний запуск перезаписує ручні правки схеми.
"""
import io
import os
import random
import re
import uuid

KICAD_SYMBOLS = r"C:\Program Files\KiCad\8.0\share\kicad\symbols"
OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "mains_detector")
PROJECT = "mains_detector"

G = 2.54
rnd = random.Random(20261123)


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




# ================================================================= символи
FP_R = "Resistor_SMD:R_0805_2012Metric_Pad1.20x1.40mm_HandSolder"
FP_LED = "LED_SMD:LED_0805_2012Metric_Pad1.15x1.40mm_HandSolder"
FP_CP = "Capacitor_SMD:CP_Elec_4x5.4"
FP_OPTO = "Package_DIP:SMDIP-4_W9.53mm_Clearance8mm"   # EL817CS; на макеті — звичайний DIP-4
FP_TB = "TerminalBlock:TerminalBlock_Altech_AK300-2_P5.00mm"
FP_HDR = "Connector_PinHeader_2.54mm:PinHeader_1x03_P2.54mm_Vertical"

R_ = std_symbol("Device", "R")
CP_ = std_symbol("Device", "C_Polarized")
LED_ = std_symbol("Device", "LED")
OPTO_ = std_symbol("Isolator", "PC817")
CONN2 = std_symbol("Connector_Generic", "Conn_01x02")
CONN3 = std_symbol("Connector_Generic", "Conn_01x03")


# ============================================================ канал детектора
def channel(n, yl, out_net, title):
    """Один канал: L → R1..R4 → світлодіод оптопари → N; індикатор зустрічно-паралельно;
    колектор оптопари → OUT і електроліт на GND (згладжує імпульси 50 Гц)."""
    yn = yl + 4 * G                                   # лінія N
    j = part(CONN2, "J%d1" % n, "L N", 25.4, yl, FP_TB, mirror="y", label_at=(17.0, yl - 5.08))
    # L: ланцюжок 4 × 0805 (робоча напруга 0805 ≤ 150 В, амплітуда мережі 325 В)
    prev = j["1"]
    for i, xs in enumerate((40.64, 50.8, 60.96, 71.12)):
        r = part(R_, "R%d%d" % (n, i + 1), "120k", xs, yl, FP_R, r=90, label_at=(xs - 3.0, yl - 5.08))
        wire(prev[0], prev[1], r["1"][0], r["1"][1])
        prev = r["2"]
    # оптопара: вивід 1 (анод) на лінії L
    xo = 99.06
    u = part(OPTO_, "U%d1" % n, "EL817C", xo, yl + G, FP_OPTO, label_at=(xo - 5.0, yl - 5.08))
    wire(prev[0], prev[1], u["1"][0], u["1"][1])
    # індикатор зустрічно-паралельно світлодіоду оптопари (анод — до N)
    xd = 83.82
    d = part(LED_, "D%d1" % n, "LED", xd, yl + 2 * G, FP_LED, r=270, label_at=(xd - 9.5, yl + 2 * G))
    assert d["2"][1] > d["1"][1]                      # анод (2) знизу — до N, катод (1) згори — до L
    wire(xd, yl, d["1"][0], d["1"][1])
    wire(d["2"][0], d["2"][1], xd, yn)
    # N
    xn = 33.02
    path(j["2"], (xn, j["2"][1]), (xn, yn), (u["2"][0], yn))
    wire(u["2"][0], u["2"][1], u["2"][0], yn)
    # вихід: колектор (4) → OUT, емітер (3) → GND, C на GND
    xc = 116.84
    wire(u["4"][0], u["4"][1], 127.0, yl)
    c = part(CP_, "C%d1" % n, "10u 16V", xc, yl + 1.5 * G, FP_CP, label_at=(xc + 2.54, yl + 1.5 * G))
    junction(xc, yl)
    gnd_at(*c["2"])
    gnd_at(*u["3"], stub=2 * G)
    label(out_net, 127.0, yl, True)
    text(title, 17.78, yl - 10.16, 1.8)


channel(1, 50.8, "MAINS_DET", "Канал 1 — мережа до УЗО → GPIO32")
channel(2, 88.9, "UZO_DET", "Канал 2 — після УЗО → GPIO33")

# --- вихід на макет / контролер
jo = part(CONN3, "J10", "OUT1 OUT2 GND", 160.02, 124.46, FP_HDR, label_at=(162.5, 119.38))
for pin, net in (("1", "MAINS_DET"), ("2", "UZO_DET")):
    wire(jo[pin][0], jo[pin][1], jo[pin][0] - 10.16, jo[pin][1])
    label(net, jo[pin][0] - 10.16, jo[pin][1], False)
wire(jo["3"][0], jo["3"][1], jo["3"][0] - G, jo["3"][1])
power("GND", jo["3"][0] - G, jo["3"][1], "L")
wire(jo["3"][0] - G, jo["3"][1], jo["3"][0] - G, jo["3"][1] + 2 * G)
pwr_flag(jo["3"][0] - G, jo["3"][1] + 2 * G)

# --- пояснення
text("Детектор 230 В на два канали. Вихід: LOW — напруга є (прошивка: INPUT_PULLUP, антидребезг 2 с).\\n"
     "Зовнішньої підтяжки немає — лише внутрішня ESP32 (~45 к).", 17.78, 25.4)
text("R×4 = 480 к: ~0,48 мА діючий (0,68 мА у піку), ~110 мВт на ланцюжок, ~28 мВт на резистор 0805.\\n"
     "Чотири послідовно — бо робоча напруга 0805 ≤ 150 В, а амплітуда мережі 325 В.\\n"
     "D×1 зустрічно-паралельно світлодіоду оптопари: світиться у від'ємну півхвилю й обмежує\\n"
     "зворотну напругу на ньому (міст і стабілітрон не потрібні).\\n"
     "Оптопара відкривається лише в додатну півхвилю — C×1 тримає вихід у LOW між імпульсами:\\n"
     "~0,2–0,3 В, пульсації ~0,1 В; LOW за ~0,2 с після появи напруги, HIGH за ~0,6 с після зникнення.",
     17.78, 137.16)
text("Ізоляція: EL817CS (SMDIP-4 9,53 мм, 8 мм по поверхні) + проріз під оптопарою на платі.\\n"
     "Ліва частина (J×1, R×1–R×4, D×1, вхід U×1) — під напругою мережі!", 17.78, 170.18)
text("Детектор напруги 230 В з оптронною розв'язкою (2 канали)", 17.78, 17.78, 2.5)

# ================================================================== запис
finalize_wires()
sch = ['(kicad_sch (version 20231120) (generator "eeschema") (generator_version "8.0")',
       '(uuid "%s")' % ROOT,
       '(paper "A4")',
       '(title_block (title "Детектор 230 В") (date "2026-11-23") (rev "1")'
       ' (company "Cloudless") (comment 1 "Згенеровано: hardware/gen_mains_detector_sch.py")'
       ' (comment 2 "Заміна модулів A3/A4 контролера; спершу — перевірка на макеті"))',
       "(lib_symbols", "\n".join(lib_symbols.values()), ")",
       "\n".join(items),
       '(sheet_instances (path "/" (page "1"))))']

os.makedirs(OUT_DIR, exist_ok=True)
io.open(os.path.join(OUT_DIR, PROJECT + ".kicad_sch"), "w", encoding="utf-8", newline="\n").write("\n".join(sch) + "\n")
pro = os.path.join(OUT_DIR, PROJECT + ".kicad_pro")
if not os.path.exists(pro):
    io.open(pro, "w", encoding="utf-8", newline="\n").write('{\n  "meta": {\n    "filename": "%s.kicad_pro",\n    "version": 1\n  }\n}\n' % PROJECT)
print("OK", len(items), "елементів")
