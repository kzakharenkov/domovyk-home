# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Імпорт SES у плату без заливок. python.exe import_ses.py <in.kicad_pcb> <route.ses> <out.kicad_pcb>
import os
import sys
import pcbnew
SRC, SES, OUT = sys.argv[1:4]
b = pcbnew.LoadBoard(SRC)
print('SES', pcbnew.ImportSpecctraSES(b, SES))
if os.environ.get('PCB_RESTORE_HV_FROM'):        # доріжки 230 В — як у вхідній платі (restore_hv.py)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import restore_hv
    _hv_src = restore_hv.restore(os.environ['PCB_RESTORE_HV_FROM'], b)

b.Save(OUT)
