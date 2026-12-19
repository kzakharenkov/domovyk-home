# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Підготовка Specctra DSN для Freerouting.
#   python dsn_prep.py <in.dsn> <out.dsn> [gnd]
#  - GND не трасується (з'єднують заливки); з 'gnd' — лишається на другий прохід;
#  - ширини, зазори, перехідні — з профілю (profile.py, змінна PCB_PROFILE);
#  - смуга заборони вздовж кожного відрізка контуру (Freerouting не знає зазору до краю).
# Профіль single: у площадок прибрано верхню мідь — F.Cu доступний лише між «перехідними» (перемичками).
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pcb_profile as prof  # noqa: E402

src, dst = sys.argv[1], sys.argv[2]
KEEP_GND = len(sys.argv) > 3 and sys.argv[3] == 'gnd'
P = prof.get()
SINGLE = P['single']
NL = chr(10)
SIG_W, CLR, VIA_D = P['sig_w'], P['clr'], P['via_d']
POWER = {}
for item in P['power'].split(','):
    if item:
        n, w = item.rsplit(':', 1)
        POWER[n] = int(w)
s = open(src, encoding='utf-8').read()


def sexpr_end(t, i):
    """Індекс за дужкою, що закриває вираз, який починається з t[i] == '('."""
    d = 0
    for j in range(i, len(t)):
        if t[j] == '(':
            d += 1
        elif t[j] == ')':
            d -= 1
            if d == 0:
                return j + 1
    raise ValueError('незакрита дужка')


if not KEEP_GND:
    s, k = re.subn(NL + r'    \(net GND' + NL + r'.*?' + NL + r'    \)', '', s, flags=re.S)
    print('GND removed:', k)

# класи: живлення й GND — геть із kicad_default, для живлення — власні класи
m = re.search(r'\(class kicad_default "" (.*?)\(circuit', s, re.S)
names = m.group(1).split()
rest = [n for n in names if n not in POWER and (KEEP_GND or n != 'GND')]
s = s[:m.start()] + '(class kicad_default "" ' + ' '.join(rest) + NL + '      (circuit' + s[m.end():]
s = re.sub(r'(\(class kicad_default .*?\(rule\s*\(width )\d+', r'\g<1>%d' % SIG_W, s, flags=re.S)
s = re.sub(r'(\(class kicad_default .*?\(clearance )\d+', r'\g<1>%d' % CLR, s, flags=re.S)
extra = ''
for n, w in POWER.items():
    if n not in names:
        continue
    extra += ('    (class P%d %s' % (w, n) + NL + '      (circuit' + NL + '        (use_via Via[0-1]_600:300_um)' + NL
              + '      )' + NL + '      (rule' + NL + '        (width %d)' % w + NL + '        (clearance %d)' % CLR + NL
              + '      )' + NL + '    )' + NL)
iw = s.index('  (wiring')
ic = s.rindex('  )', 0, iw)          # кінець network
s = s[:ic] + extra + s[ic:]

# загальні правила структури
ms = re.search(r'\(structure.*?\(rule(.*?)\n    \)', s, re.S)
rule = re.sub(r'\(width \d+\)', '(width %d)' % SIG_W, ms.group(1))
rule = re.sub(r'\(clearance \d+\)', '(clearance %d)' % CLR, rule)
rule = re.sub(r'\(clearance \d+ \(type default_smd\)\)', '(clearance %d (type default_smd))' % CLR, rule)
if CLR >= 400:
    rule = re.sub(r'\(clearance \d+ \(type smd_smd\)\)', '(clearance %d (type smd_smd))' % CLR, rule)
s = s[:ms.start(1)] + rule + s[ms.end(1):]

# площадки: перехідні — під дротинку; для одношарової — без верхньої міді
out, pos = [], 0
for mp in re.finditer(r'\(padstack ', s):
    if mp.start() < pos:
        continue
    e = sexpr_end(s, mp.start())
    block = s[mp.start():e]
    if block.startswith('(padstack "Via') or block.startswith('(padstack Via'):
        if VIA_D:
            block = re.sub(r'\(circle (F|B)\.Cu \d+', lambda q: '(circle %s.Cu %d' % (q.group(1), VIA_D), block)
    elif SINGLE and ' B.Cu ' in block and ' F.Cu ' in block:
        # лише наскрізні площадки; SMD нижнього боку в DSN описані як F.Cu і перевертаються
        # розміщенням «back» — їх не чіпати
        i = 0
        while True:
            i = block.find('(shape (', i)
            if i < 0:
                break
            j = sexpr_end(block, i)
            if ' F.Cu ' in block[i:j][:40]:
                k0 = block.rfind(NL, 0, i)
                block = block[:k0] + block[j:]
            else:
                i = j
    out.append(s[pos:mp.start()] + block)
    pos = e
s = ''.join(out) + s[pos:]

# смуги заборони вздовж контуру
mb = re.search(r'\(boundary\s*\(path pcb 0\s+([-\d\s.]+)\)', s)
v = [float(x) for x in mb.group(1).split()]
pts = list(zip(v[0::2], v[1::2]))
E = 600 if CLR >= 400 else 400
ko = ''
for (x1, y1), (x2, y2) in zip(pts, pts[1:]):
    a, b, c, d = min(x1, x2) - E, min(y1, y2) - E, max(x1, x2) + E, max(y1, y2) + E
    for lay in ('F.Cu', 'B.Cu'):
        ko += '    (keepout "" (polygon %s 0  %d %d  %d %d  %d %d  %d %d  %d %d))' % (lay, a, b, c, b, c, d, a, d, a, b) + NL
iv = s.index('    (via "Via') if '    (via "Via' in s else s.index('    (via Via')
s = s[:iv] + ko + s[iv:]
open(dst, 'w', encoding='utf-8').write(s)
print('ok', dst, 'профіль', P['name'])
