# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov
# python.exe export_dsn.py <in.kicad_pcb> <out.dsn>
import sys
import pcbnew
b = pcbnew.LoadBoard(sys.argv[1])
print('dsn', pcbnew.ExportSpecctraDSN(b, sys.argv[2]))
