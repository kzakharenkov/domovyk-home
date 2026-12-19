# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Доріжки й перехідні кіл класу HV — точно як у вхідній платі. ImportSpecctraSES замінює всі доріжки вмістом
# SES, а зафіксовані (dsn_hv_fix.py) Freerouting пише туди не всі. import_ses.py і finish.py викликають
# restore() одразу після імпорту, якщо задано PCB_RESTORE_HV_FROM=<вхідна плата> (route.sh робить це сам разом
# із PCB_DSN_HOOK). Окремо:
#   "C:\Program Files\KiCad\8.0\bin\python.exe" restore_hv.py <вхідна плата> <плата> <вихід>
import fnmatch
import json
import os
import sys
import pcbnew


def hv_nets(src, board, classes=('HV',)):
    """Кола класів classes. FIX — розведені вручну поруч із 230 В (котушка реле): їх доріжки теж повертаються,
    але заливку біля них не вирізають."""
    pro = json.load(open(src[:-len('.kicad_pcb')] + '.kicad_pro', encoding='utf-8'))
    pats = [x['pattern'] for x in pro['net_settings'].get('netclass_patterns') or [] if x['netclass'] in classes]
    return {str(n) for n in board.GetNetInfo().NetsByName().keys() if any(fnmatch.fnmatchcase(str(n), q) for q in pats)}


def cut_gnd(src, b, zones, clr_mm=None):
    """Заливки GND не ближче clr_mm (PCB_HV_CLR, типово 3,15 мм) до міді кіл HV: скриптова заливка не бачить
    правил .kicad_dru (у GUI KiCad вони діють), тож мідь HV, розширена на зазор, вирізається з контуру зон."""
    clr = pcbnew.FromMM(clr_mm if clr_mm is not None else float(os.environ.get('PCB_HV_CLR', '3150')) / 1000)
    err = pcbnew.FromMM(0.01)
    hvn = hv_nets(src, b)

    # ERROR_LOC у SWIG непрозорий — TransformShapeToPolygon не викликати. Мідь — опуклими многокутниками з
    # запасом (доріжка — прямокутник з квадратними кінцями, пад — його рамка), потім усе розширюється на зазор
    def rect(cut, pts):
        c = pcbnew.SHAPE_LINE_CHAIN()
        for x, y in pts:
            c.Append(int(x), int(y))
        c.SetClosed(True)
        cut.AddOutline(c)

    keep = []
    for z in zones:
        layer = z.GetLayer()
        cut = pcbnew.SHAPE_POLY_SET()
        for t in b.GetTracks():
            if t.GetNetname() not in hvn or not t.IsOnLayer(layer):
                continue
            w = t.GetWidth() / 2
            if t.Type() == pcbnew.PCB_VIA_T:
                p0 = t.GetPosition()
                rect(cut, [(p0.x - w, p0.y - w), (p0.x + w, p0.y - w), (p0.x + w, p0.y + w), (p0.x - w, p0.y + w)])
                continue
            s0, e0 = t.GetStart(), t.GetEnd()
            dx, dy = e0.x - s0.x, e0.y - s0.y
            ln = (dx * dx + dy * dy) ** 0.5 or 1.0
            ux, uy = dx / ln * w, dy / ln * w          # уздовж (квадратні кінці)
            nx, ny = -uy, ux                           # поперек
            rect(cut, [(s0.x - ux + nx, s0.y - uy + ny), (e0.x + ux + nx, e0.y + uy + ny),
                       (e0.x + ux - nx, e0.y + uy - ny), (s0.x - ux - nx, s0.y - uy - ny)])
        for fp in b.GetFootprints():
            for pd in fp.Pads():
                if pd.GetNetname() in hvn and pd.IsOnLayer(layer):
                    bb = pd.GetBoundingBox()
                    rect(cut, [(bb.GetLeft(), bb.GetTop()), (bb.GetRight(), bb.GetTop()),
                               (bb.GetRight(), bb.GetBottom()), (bb.GetLeft(), bb.GetBottom())])
        for hz in b.Zones():
            if not hz.GetIsRuleArea() and hz.GetNetname() in hvn and hz.IsOnLayer(layer):
                cut.BooleanAdd(pcbnew.SHAPE_POLY_SET(hz.Outline()), pcbnew.SHAPE_POLY_SET.PM_FAST)
        cut.Simplify(pcbnew.SHAPE_POLY_SET.PM_FAST)
        cut.Inflate(clr, pcbnew.CORNER_STRATEGY_ROUND_ALL_CORNERS, err)
        # контур зони — на місці: SetOutline забирає об'єкт у власність, і Python потім звільняє його вдруге
        z.Outline().BooleanSubtract(cut, pcbnew.SHAPE_POLY_SET.PM_STRICTLY_SIMPLE)
        keep.append(cut)
    print('cut_gnd: з заливок GND вирізано мідь кіл HV із зазором %.2f мм' % pcbnew.ToMM(clr))


def restore(src, b):
    a = pcbnew.LoadBoard(src)
    hvn = hv_nets(src, a, ('HV', 'FIX'))
    gone = [t for t in b.GetTracks() if t.GetNetname() in hvn]
    for t in gone:
        b.Delete(t)
    n = 0
    for t in a.GetTracks():
        if t.GetNetname() in hvn:
            c = t.Duplicate()
            c.SetNet(b.FindNet(t.GetNetname()))
            b.Add(c)
            n += 1
    print('restore_hv: кіл HV %d, доріжок і перехідних: знято %d, повернуто %d' % (len(hvn), len(gone), n))
    return a          # тримати живою, поки живе b (SWIG)


if __name__ == '__main__':
    src, cur, out = sys.argv[1:4]
    b = pcbnew.LoadBoard(cur)
    keep = restore(src, b)
    pcbnew.ZONE_FILLER(b).Fill(b.Zones())
    pcbnew.SaveBoard(out, b)
