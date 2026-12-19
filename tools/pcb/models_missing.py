# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov, Mykhailo Virych
"""Які посадкові місця плати не мають 3D-моделі (або модель не знайдено на диску).

  python tools/pcb/models_missing.py <плата.kicad_pcb> [тека 3D-моделей KiCad]

Друкує позначення, посадкове місце й габарит з шару F.Fab / F.CrtYd — під спрощені моделі
(tools/pcb/render_boards.py).
"""
import os
import re
import sys


def blocks(text, head):
    """Верхньорівневі s-вирази, що починаються з (head ..."""
    out, i = [], 0
    key = "(" + head
    while True:
        i = text.find(key, i)
        if i < 0:
            return out
        depth, j = 0, i
        while True:
            c = text[j]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    break
            elif c == '"':
                j = text.index('"', j + 1)
            j += 1
        out.append(text[i:j + 1])
        i = j + 1


def main():
    pcb = open(sys.argv[1], encoding="utf-8").read()
    mdir = sys.argv[2] if len(sys.argv) > 2 else r"C:\Program Files\KiCad\9.0\share\kicad\3dmodels"
    for fp in blocks(pcb, "footprint "):
        name = re.match(r'\(footprint "([^"]+)"', fp).group(1)
        ref = re.search(r'\(property "Reference" "([^"]*)"', fp)
        ref = ref.group(1) if ref else "?"
        models = re.findall(r'\(model "([^"]+)"', fp)
        ok = False
        for m in models:
            p = m.replace("${KICAD8_3DMODEL_DIR}", mdir).replace("${KICAD9_3DMODEL_DIR}", mdir)
            p2 = os.path.splitext(p)[0] + ".step"
            if os.path.exists(p) or os.path.exists(p2):
                ok = True
        if ok or "MountingHole" in name:
            continue
        xs, ys = [], []
        for layer in ("F.Fab", "F.CrtYd", "F.SilkS"):
            for m in re.finditer(r'\((?:fp_line|fp_rect)\s+\(start ([-\d.]+) ([-\d.]+)\)\s+\(end ([-\d.]+) ([-\d.]+)\)[\s\S]*?\(layer "' + re.escape(layer) + r'"\)', fp):
                xs += [float(m.group(1)), float(m.group(3))]
                ys += [float(m.group(2)), float(m.group(4))]
            if xs:
                break
        size = "%.1f×%.1f мм (%s..%s, %s..%s)" % (max(xs) - min(xs), max(ys) - min(ys), min(xs), max(xs), min(ys), max(ys)) if xs else "габарит невідомий"
        print("%-6s %-55s %s %s" % (ref, name, size, "немає моделі" if not models else "модель не знайдено: " + models[0]))


if __name__ == "__main__":
    main()
