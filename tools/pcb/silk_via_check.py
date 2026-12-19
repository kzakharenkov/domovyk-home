# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Шовкографія над перехідними отворами — DRC KiCad цього не ловить (перехідні під маскою).
    "C:\\Program Files\\KiCad\\8.0\\bin\\python.exe" tools/pcb/silk_via_check.py <плата.kicad_pcb> [запас_мм=0.1]

Перевіряє за реальними штрихами (не рамкою) видимі тексти шовкографії — позначення, значення,
написи посадкових місць і плати — та графіку шовкографії плати: жоден штрих не ближче ніж
«запас» до краю перехідного. Код виходу 1, якщо є перетини.
"""
import sys

import pcbnew

P = sys.argv[1]
MARGIN = float(sys.argv[2]) if len(sys.argv) > 2 else 0.1
mm = pcbnew.FromMM
tomm = pcbnew.ToMM
b = pcbnew.LoadBoard(P)
SILK = {pcbnew.F_SilkS: "F", pcbnew.B_SilkS: "B"}

vias = [t for t in b.GetTracks() if t.GetClass() == "PCB_VIA"]


def items():
    """(назва, елемент, форма)"""
    for fp in b.GetFootprints():
        texts = [fp.Reference(), fp.Value()] + [g for g in fp.GraphicalItems() if g.GetClass() == "PCB_TEXT"]
        for t in texts:
            if t.GetLayer() in SILK and t.IsVisible():
                yield "%s «%s»" % (fp.GetReference(), t.GetShownText(False)), t, t.GetEffectiveTextShape()
    for d in b.GetDrawings():
        if d.GetLayer() not in SILK:
            continue
        if d.GetClass() == "PCB_TEXT":
            yield "напис «%s»" % d.GetShownText(False), d, d.GetEffectiveTextShape()
        else:
            yield d.GetClass(), d, d.GetEffectiveShape()


bad = 0
for name, it, shape in items():
    bb = it.GetBoundingBox()
    for v in vias:
        c = v.GetPosition()
        r = int(v.GetWidth() / 2 + mm(MARGIN))
        if not bb.Inflate(r).Contains(c):          # швидке відсікання за рамкою
            continue
        if shape.Collide(pcbnew.SEG(c, c), r):
            bad += 1
            print("%s [%s] над перехідним %s @(%.2f, %.2f)" % (
                name, SILK[it.GetLayer()], v.GetNetname(), tomm(c.x), tomm(c.y)))
print("шовкографія над перехідними (запас %.2f мм): %d" % (MARGIN, bad))
sys.exit(1 if bad else 0)
