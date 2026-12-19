# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# G-код (GRBL, для Candle) з вивантаження cnc_export.py.
# python cnc_gcode.py <board.json> <out_dir> [double|single|single_b]
# Кожен інструмент — окремий файл (GRBL не знає M6). Z0 — поверхня міді.
#  double (типово, плата контролера): нуль XY — лівий нижній кут плати; нижній шар і обрізка — дзеркально
#    відносно вертикальної осі X = W/2: плату перевертають «зліва направо» на штифтах у двох базових отворах.
#  single (тестова плата): мідь лише зверху; нуль XY — лівий нижній кут ЗАГОТОВКИ, плата — по центру;
#    файли: смужка перевірки глибини, ізоляція + підписи + накернення отворів (V-фреза), обрізка без перемичок.
import json
import math
import os
import sys

from shapely.geometry import LineString, Polygon
from shapely.geometry.polygon import orient
from shapely.ops import unary_union

SRC, OUT = sys.argv[1:3]
PROFILE = sys.argv[3] if len(sys.argv) > 3 else 'double'

# ---------------------------------------------------------------- параметри (мм, мм/хв)
Z_SAFE = 2.0           # переїзди
SPINDLE = 1000         # S для GRBL ($30 — максимум шпинделя)

ISO_W = 0.2            # ширина різу V-фрези на глибині ISO_Z (30° 0,1 мм на ~0,15 мм ≈ 0,18)
ISO_Z = -0.1           # глибина ізоляції (мідь 35 мкм + запас; з картою висот Candle)
ISO_PASSES = 2         # проходів ізоляції: кожен наступний на ISO_STEP далі від міді
ISO_STEP = 0.15        # (усі шляхи щонайменше на ISO_W/2 від будь-якої міді — мідь не зачіпає)
ISO_FEED = 150
ISO_PLUNGE = 60

DRILL_Z = -1.9         # наскрізь 1,6 мм + запас
DRILL_FEED = 60
PIN_Z = -4.0           # базові отвори — ще й у жертовну підкладку
VIA_DRILL = 0.9        # перехідні — під дротинку (у файлі плати Freerouting лишив 0,3)
DRILL_MAP = {0.8: 0.9, 0.9: 0.9, 0.95: 1.0, 1.0: 1.0, 1.1: 1.1}   # отвір → свердло

MILL_D = 1.0           # кінцева фреза для отворів ⌀3,2 і обрізки
MILL_Z = -1.8
MILL_STEP = 0.3        # глибина за прохід
MILL_FEED = 120
MILL_PLUNGE = 40
TAB_W = 3.0            # перемички, що тримають плату
TAB_H = 0.6            # товщина перемички

PIN_OFF = 5.0          # базові отвори ⌀1 (штифти — дріт 1 мм) на осі X = W/2, на 5 мм за платою
BLANK = None           # (ширина, висота) заготовки — плата по центру, нуль у куті заготовки
TABS = True

if PROFILE == 'single':
    # V-фреза 30° × 0,1: ширина ≈ 0,1 + 0,54 × глибина (0,13 мм → 0,17); зазори на платі 0,3 → 3 проходи, де є місце
    ISO_W, ISO_Z, ISO_PASSES, ISO_STEP = 0.22, -0.08, 3, 0.15   # тест доріжок 2026-11-22: мідь прорізає 0,08, борозна ~0,2–0,25
    ISO_FEED, ISO_PLUNGE = 100, 30
    SPOT_Z = -0.3          # накернення центрів отворів — свердлити вручну
    DEPTHS = [-0.05, -0.08, -0.10, -0.12]   # смужка перевірки глибини на полі заготовки
    MILL_D, MILL_Z, MILL_STEP, MILL_FEED, MILL_PLUNGE = 1.5, -1.7, 0.3, 80, 30
    TABS = False           # плата тримається на двосторонньому скотчі
    BLANK = (45.0, 25.0)

# single_b — одношарова з міддю на B.Cu (профіль трасування single; перехідник adapter-s3 — фізично мідь зверху,
# у KiCad намальований дзеркально): фрезерують бік B.Cu, тож ізоляція, лунки отворів і обрізка — дзеркально; режими різу — як single; заготовка — плата + поля
# BLANK_MARGIN під затискачі (WORK-RULES.md §5: без скотчу, обрізка з перемичками)
SIDE_B = PROFILE == 'single_b'
BLANK_MARGIN = 0.0
if SIDE_B:
    ISO_W, ISO_Z, ISO_PASSES, ISO_STEP = 0.22, -0.08, 3, 0.15
    ISO_FEED, ISO_PLUNGE = 100, 30
    SPOT_Z = -0.3
    DEPTHS = [-0.05, -0.08, -0.10, -0.12]
    MILL_D, MILL_Z, MILL_STEP, MILL_FEED, MILL_PLUNGE = 1.5, -1.7, 0.3, 80, 30
    TABS = True
    BLANK_MARGIN = 8.0

d = json.load(open(SRC))
ex = [p[0] for p in d['edge']]
ey = [p[1] for p in d['edge']]
XMIN, XMAX, YMIN, YMAX = min(ex), max(ex), min(ey), max(ey)
W, H = XMAX - XMIN, YMAX - YMIN
if BLANK_MARGIN:
    BLANK = (round(W + 2 * BLANK_MARGIN), round(H + 2 * BLANK_MARGIN))
OX, OY = ((BLANK[0] - W) / 2, (BLANK[1] - H) / 2) if BLANK else (0.0, 0.0)


def to_m(x, y, bottom):
    # KiCad: Y донизу → верстат: Y догори; низ — дзеркало по X
    return ((XMAX - x) if bottom else (x - XMIN)) + OX, (YMAX - y) + OY


def f(v):
    s = '%.3f' % v
    return '0.000' if s == '-0.000' else s


class G:
    def __init__(self, name, title):
        self.name, self.lines = name, []
        zero = ('left-bottom BLANK corner %gx%g' % BLANK) if BLANK else 'left-bottom board corner'
        self.lines += ['(%s)' % title, '(Cloudless %s - %s)' % (os.path.basename(SRC).split('.')[0], name),
                       '(XY0 = %s, Z0 = copper surface)' % zero,
                       'G21 G90 G17 G94', 'G0 Z%s' % f(Z_SAFE), 'M3 S%d' % SPINDLE, 'G4 P3']
        self.length = 0.0

    def path(self, pts, z, feed, plunge, closed=False):
        if closed:
            pts = list(pts) + [pts[0]]
        x0, y0 = pts[0]
        self.lines += ['G0 X%s Y%s' % (f(x0), f(y0)), 'G1 Z%s F%d' % (f(z), plunge)]
        first = True
        for (x, y) in pts[1:]:
            self.lines.append('G1 X%s Y%s%s' % (f(x), f(y), ' F%d' % feed if first else ''))
            first = False
        self.lines.append('G0 Z%s' % f(Z_SAFE))
        self.length += LineString(pts).length

    def drill(self, x, y, z=DRILL_Z):
        self.lines += ['G0 X%s Y%s' % (f(x), f(y)), 'G1 Z%s F%d' % (f(z), DRILL_FEED),
                       'G0 Z%s' % f(Z_SAFE)]

    def save(self):
        self.lines += ['G0 Z%s' % f(Z_SAFE), 'M5', 'G0 X0 Y0', 'M30']
        # Candle/GRBL: лише ASCII у коментарях
        txt = '\n'.join(self.lines) + '\n'
        txt = txt.encode('ascii', 'replace').decode()
        open(os.path.join(OUT, self.name), 'w', newline='\n').write(txt)


def nearest_order(items, start=(0.0, 0.0), key=lambda it: it[0]):
    # жадібний обхід — менше холостих переїздів
    left, out, cur = list(items), [], start
    while left:
        i = min(range(len(left)), key=lambda k: math.dist(cur, key(left[k])))
        it = left.pop(i)
        out.append(it)
        cur = it[-1] if isinstance(it, list) else key(it)
    return out


# ---------------------------------------------------------------- ізоляція
def isolation(layer, bottom, fname, title, extra=None):
    copper = unary_union([Polygon(p[0], p[1:]).buffer(0) for p in d[layer]])
    board = Polygon(d['edge'])
    paths = []
    for i in range(ISO_PASSES):
        r = ISO_W / 2 + i * ISO_STEP
        grown = copper.buffer(r, quad_segs=8).simplify(0.01)
        geoms = getattr(grown, 'geoms', [grown])
        for g in geoms:
            for ring in [g.exterior] + list(g.interiors):
                # частини контуру за краєм плати не потрібні
                cut = LineString(ring.coords).intersection(board)
                for ln in getattr(cut, 'geoms', [cut]):
                    if ln.is_empty or ln.length < 0.05 or ln.geom_type != 'LineString':
                        continue
                    paths.append([to_m(x, y, bottom) for x, y in ln.coords])
    paths = nearest_order(paths)
    g = G(fname, title)
    for p in paths:
        closed = math.dist(p[0], p[-1]) < 1e-6
        g.path(p[:-1] if closed else p, ISO_Z, ISO_FEED, ISO_PLUNGE, closed)
    if extra:
        extra(g)
    g.save()
    return len(paths), g.length


# ---------------------------------------------------------------- одношарова: підписи й накернення
def engrave_and_spots(g):
    # штрихи підписів (User.1) — зшиваємо відрізки, що сходяться кінцями, у ламані
    segs = [[tuple(to_m(x, y, SIDE_B)) for x, y in s] for s in d.get('engrave', [])]
    lines = []
    for a, b in segs:
        for ln in lines:
            if math.dist(ln[-1], a) < 1e-4:
                ln.append(b)
                break
        else:
            lines.append([a, b])
    g.lines.append('(pidpysy vyvodiv)')
    for ln in nearest_order(lines):
        g.path(ln, ISO_Z, ISO_FEED, ISO_PLUNGE)
    # центри отворів — лунка під ручне свердло
    g.lines.append('(nakernennia otvoriv z %s)' % f(SPOT_Z))
    for (x, y) in nearest_order([to_m(h['x'], h['y'], SIDE_B) for h in d['holes']], key=lambda p: p):
        g.lines += ['G0 X%s Y%s' % (f(x), f(y)), 'G1 Z%s F%d' % (f(SPOT_Z), ISO_PLUNGE),
                    'G0 Z%s' % f(Z_SAFE)]


def depth_test():
    # 4 вертикальні лінії на лівому полі заготовки: глибини зліва направо — DEPTHS
    g = G('0_depth_test.nc', 'Perevirka hlybyny V-frezy: liniyi zliva napravo %s mm'
          % ' '.join(f(-z) for z in DEPTHS))
    x_max = OX - MILL_D / 2 - 0.7          # не заходити на траєкторію обрізки
    step = min(1.5, (x_max - 1.0) / (len(DEPTHS) - 1))   # широко — зручно роздивитися під лупою
    for i, z in enumerate(DEPTHS):
        x = 1.0 + i * step
        g.path([(x, OY + 3), (x, OY + H - 3)], z, ISO_FEED, ISO_PLUNGE)
    g.save()


# ---------------------------------------------------------------- свердління (з боку F)
def drills():
    groups = {}
    for h in d['holes']:
        if h['d'] >= 3:
            continue                       # ⌀3,2 — фрезою у файлі обрізки
        bit = VIA_DRILL if h['ref'] == 'via' else DRILL_MAP.get(h['d'], h['d'])
        x, y = to_m(h['x'], h['y'], False)
        pts = [(x, y)]
        if h['slot']:
            # паз — ряд отворів кроком bit/2 уздовж осі
            a = math.radians(h['ang'])
            half = (h['len'] - bit) / 2
            n = max(1, math.ceil(2 * half / (bit / 2)))
            ux, uy = math.cos(a), math.sin(a)   # Y у верстаті перевернутий — знак кута теж
            pts = [(x + ux * (-half + 2 * half * k / n), y + uy * (-half + 2 * half * k / n))
                   for k in range(n + 1)]
        groups.setdefault(bit, []).extend(pts)
    res = {}
    for bit, pts in sorted(groups.items()):
        name = '2_drill_%.1fmm.nc' % bit
        g = G(name, 'Drill %.1f mm, z %s' % (bit, f(DRILL_Z)))
        if bit == 1.0:
            # базові отвори для перевертання — тим самим свердлом, глибше в підкладку
            for (px, py) in [(W / 2, -PIN_OFF), (W / 2, H + PIN_OFF)]:
                g.drill(px, py, PIN_Z)
        for (x, y) in nearest_order(pts, key=lambda p: p):
            g.drill(x, y)
        g.save()
        res[bit] = len(pts)
    return res


def drills_single_b():
    # одношарова з міддю на B.Cu: усі отвори одним свердлом ⌀1,0 (і перемички — МГТФ проходить), з того ж нуля
    # заготовки, до обрізки; потрібна жертовна підкладка під заготовкою (DRILL_Z — наскрізь 1,6 мм + запас)
    pts = [to_m(h['x'], h['y'], True) for h in d['holes'] if h['d'] < 3]
    g = G('2_drill_1.0mm.nc', 'Sverdlo 1.0 mm: usi otvory, z %s (pidkladka pid zahotovkoiu)' % f(DRILL_Z))
    for (x, y) in nearest_order(pts, key=lambda p: p):
        g.drill(x, y)
    g.save()
    return len(pts)


# ---------------------------------------------------------------- отвори ⌀3,2 і обрізка (з боку B)
def mill_cut(name='4_cut_mill_%.1fmm.nc', bottom=True):
    g = G(name % MILL_D, 'Kincheva freza %.1f mm: otvory 3.2 i obrizka' % MILL_D)
    levels = []
    z = 0.0
    while z > MILL_Z + 1e-6:
        z = max(MILL_Z, z - MILL_STEP)
        levels.append(z)
    # отвори кріплення — коло по центру фрези
    for h in nearest_order([h for h in d['holes'] if h['d'] >= 3],
                           key=lambda h: to_m(h['x'], h['y'], True)):
        cx, cy = to_m(h['x'], h['y'], bottom)
        r = h['d'] / 2 - MILL_D / 2
        circ = [(cx + r * math.cos(2 * math.pi * k / 48), cy + r * math.sin(2 * math.pi * k / 48))
                for k in range(48)]
        for z in levels:
            g.path(circ, z, MILL_FEED, MILL_PLUNGE, closed=True)
    # контур — зовні плати на радіус фрези
    board = Polygon([to_m(x, y, bottom) for x, y in d['edge']])
    ring = board.buffer(MILL_D / 2, quad_segs=8, join_style=1)
    if PROFILE == 'single':
        # проти годинникової навколо плати при M3 — зустрічне фрезерування, м'якше для 3018
        ring = orient(ring, 1.0)
    ring = ring.exterior
    L = ring.length
    # перемички — посередині довгих сторін (по 2) і коротких (по 1): ставимо за довжиною контуру
    tab_pos = [L * k / 6 for k in range(6)]
    z_tab = MILL_Z + TAB_H if MILL_Z + TAB_H < 0 else -0.1
    for z in levels:
        if z >= z_tab or not TABS:
            g.path(list(ring.coords)[:-1], z, MILL_FEED, MILL_PLUNGE, closed=True)
            continue
        # нижче перемичок: різати ділянками між ними, над перемичкою підійматися до z_tab
        pts = []
        step = 0.5
        n = int(L / step)
        for k in range(n + 1):
            s = L * k / n
            p = ring.interpolate(s)
            on_tab = any(abs(((s - t + L / 2) % L) - L / 2) < TAB_W / 2 + MILL_D / 2 for t in tab_pos)
            pts.append((p.x, p.y, z_tab if on_tab else z))
        x0, y0, z0 = pts[0]
        g.lines += ['G0 X%s Y%s' % (f(x0), f(y0)), 'G1 Z%s F%d' % (f(z0), MILL_PLUNGE)]
        prev_z = z0
        for (x, y, zz) in pts[1:]:
            if zz != prev_z:
                g.lines.append('G1 Z%s F%d' % (f(zz), MILL_PLUNGE))
                prev_z = zz
            g.lines.append('G1 X%s Y%s F%d' % (f(x), f(y), MILL_FEED))
        g.lines.append('G0 Z%s' % f(Z_SAFE))
    g.save()


os.makedirs(OUT, exist_ok=True)
print('Плата %.2f × %.2f мм' % (W, H))
if PROFILE in ('single', 'single_b'):
    print('Заготовка %g × %g, плата зміщена на X %.2f, Y %.2f' % (BLANK + (OX, OY)))
    depth_test()
    print('Ізоляція: %d шляхів, %.0f мм' % isolation('B' if SIDE_B else 'F', SIDE_B, '1_isolation_vbit.nc',
                                                     'Izoliatsiia, pidpysy, nakernennia - V-freza 30x0.1'
                                                     + (' (nyzhnii bik B.Cu, dzerkalno)' if SIDE_B else ''),
                                                     engrave_and_spots))
    if SIDE_B:
        print('Свердління ⌀1,0: %d отворів' % drills_single_b())
    mill_cut(('3_cut_%.1fmm.nc' if SIDE_B else '2_cut_%.1fmm.nc'), bottom=SIDE_B)
    print('Обрізка готова')
else:
    print('F ізоляція: %d шляхів, %.0f мм' % isolation('F', False, '1_top_isolation.nc',
                                                         'Verkhnii shar F.Cu, V-freza'))
    print('Свердла:', drills())
    print('B ізоляція: %d шляхів, %.0f мм' % isolation('B', True, '3_bottom_isolation.nc',
                                                         'Nyzhnii shar B.Cu dzerkalno, V-freza'))
    mill_cut()
    print('Обрізка готова')
