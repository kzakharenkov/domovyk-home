# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov
# Імпорт SES у плату без заливок. python.exe import_ses.py <in.kicad_pcb> <route.ses> <out.kicad_pcb>
import sys
import pcbnew
SRC, SES, OUT = sys.argv[1:4]
b = pcbnew.LoadBoard(SRC)
print('SES', pcbnew.ImportSpecctraSES(b, SES))

b.Save(OUT)
