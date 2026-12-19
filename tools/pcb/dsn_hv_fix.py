# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Хук DSN для плат з частиною 230 В, що вже розведена (route.sh, PCB_DSN_HOOK=tools/pcb/dsn_hv_fix.py):
#   python dsn_hv_fix.py <route_in.dsn>
#  - доріжки кіл класу HV — (type fix): Freerouting їх не рухає й не перекладає;
#  - зазор класу HV — PCB_HV_CLR мкм (типово 3150): низьковольтні доріжки тримаються далі 3 мм від міді 230 В
#    (доріжок, площадок і зон-«plane» — KiCad експортує зони як plane свого кола).
# Правила ізоляції плати (.kicad_dru) перевіряє DRC після трасування; хук лише не дає Freerouting їх порушити.
import os
import re
import sys

p = sys.argv[1]
CLR = int(os.environ.get('PCB_HV_CLR', '3150'))
s = open(p, encoding='utf-8').read()
m = re.search(r'\(class HV((?:\s+(?:"[^"]*"|[^\s()]+))+)', s)
if not m:
    raise SystemExit('dsn_hv_fix: класу HV у DSN немає')
hv = set(n.strip('"') for n in re.findall(r'"[^"]*"|[^\s()]+', m.group(1)))
# клас FIX — кола, розведені вручну поруч із 230 В з меншим зазором (котушка реле біля його контактів):
# доріжки теж фіксуються (restore_hv.py їх повертає), але зазор і заборони — звичайні
mf = re.search(r'\(class FIX((?:\s+(?:"[^"]*"|[^\s()]+))+)', s)
fixn = set(n.strip('"') for n in re.findall(r'"[^"]*"|[^\s()]+', mf.group(1))) if mf else set()
a = m.start()
e = s.index('(clearance', a)
s = s[:e] + re.sub(r'\(clearance \d+\)', '(clearance %d)' % CLR, s[e:], count=1)
n = 0


def fix(w):
    global n
    m = re.search(r'\(net (?:"([^"]*)"|([^\s()]+))\)', w.group(0))
    net = m.group(1) if m.group(1) is not None else m.group(2)
    if net in hv or net in fixn:
        n += 1
        return w.group(0).replace('(type route)', '(type fix)')
    return w.group(0)


s = re.sub(r'\(wire \(path [^\n]*?\(type route\)\)', fix, s)

# Зони 230 В (plane) Freerouting вважає площинами живлення й зазору класу до них не тримає — навколо кожної
# заборона на тому ж шарі: контур зони, розширений на CLR (shapely, кути — фаскою)
from shapely.geometry import Polygon  # noqa: E402
ko = []
for net, lay, pts in re.findall(r'\(plane "?([^"\n]*?)"? \(polygon (\S+) 0((?:\s+-?\d+\s+-?\d+)+)\s*\)', s):
    if net not in hv:
        continue
    v = list(map(int, pts.split()))
    g = Polygon(list(zip(v[0::2], v[1::2]))).buffer(CLR, join_style=3, mitre_limit=2)
    xy = ' '.join('%d %d' % (round(x), round(y)) for x, y in list(g.exterior.coords))
    ko.append('    (keepout "" (polygon %s 0  %s))' % (lay, xy))
if ko:
    i = s.index('(keepout') if '(keepout' in s else s.index('(via ')
    i = s.rindex('\n', 0, i) + 1
    s = s[:i] + '\n'.join(ko) + '\n' + s[i:]
open(p, 'w', encoding='utf-8').write(s)
print("dsn_hv_fix: кіл HV %d, доріжок зафіксовано %d, заборон навколо зон %d, зазор %d мкм" % (len(hv), n, len(ko), CLR))
