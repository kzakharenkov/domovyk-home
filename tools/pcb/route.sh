#!/bin/bash
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Автотрасування плати KiCad 8: розставлена плата без трас → сигнали (Freerouting) → GND (Freerouting)
# → заливки GND і (для fab) зшивальні отвори → DRC.
#   tools/pcb/route.sh <in.kicad_pcb> <out.kicad_pcb> [проходів=40]
# Профіль виготовлення — PCB_PROFILE=fab|cnc|single (pcb_profile.py): ширини, зазори, перехідні,
# зшивання заливок. Проміжні файли — у $TEMP/pcb-route.
# PCB_DSN_HOOK=<скрипт.py> — ще один крок над DSN після dsn_prep (напр. tools/pcb/dsn_hv_fix.py для плат 230 В).
# PCB_GND_FIRST=1 — GND у першому проході (без дротяних перемичок там, де сигнали обгороджують землю).
set -e
T="$(cd "$(dirname "$0")" && pwd)"
K="/c/Program Files/KiCad/8.0/bin"
J="$T/bin/jre/bin/java.exe"
JAR="$(ls "$T"/bin/freerouting-*.jar | tail -1)"
[ -x "$J" ] && [ -f "$JAR" ] || { echo "немає Java/Freerouting — запустіть tools/pcb/fetch_tools.sh"; exit 1; }
IN="$(cygpath -m "$(realpath "$1")")"
OUT="$(cygpath -m "$(realpath -m "$2")")"
MP=${3:-40}
# файл правил Freerouting із профілю (cnc/single: дорогі перехідні або дорогий верхній шар), без fanout
RULES="$(python -I "$T/pcb_profile.py")"
FRX=""
[ -n "$RULES" ] && FRX="-dr $(cygpath -m "$T/$RULES") --router.fanout.enabled=false"
echo "профіль: ${PCB_PROFILE:-fab}${RULES:+, правила $RULES}"
W="${TEMP:-/tmp}/pcb-route"
rm -rf "$W" && mkdir -p "$W" && cd "$W"
cp "$IN" p0.kicad_pcb
PRO="${IN%.kicad_pcb}.kicad_pro"; [ -f "$PRO" ] && cp "$PRO" p0.kicad_pro
DRU="${IN%.kicad_pcb}.kicad_dru"; [ -f "$DRU" ] && cp "$DRU" r2.kicad_dru
# cnc: SMD-площадки GND одразу виводяться перехідними на нижню заливку (інакше лишаються в острівцях)
# (для щільної заводської плати — лише перелічені площадки, PCB_GND_FANOUT_PADS="U1.2,U3.9")
{ [ "${PCB_PROFILE:-fab}" = "cnc" ] || [ -n "${PCB_GND_FANOUT_PADS:-}" ]; } && "$K/python.exe" "$T/gnd_fanout.py" p0.kicad_pcb p0.kicad_pcb 2>&1 | grep -v leak
"$K/python.exe" "$T/export_dsn.py" p0.kicad_pcb p0.dsn 2>&1 | grep -v leak
# PCB_GND_FIRST=1 — GND трасується вже в першому проході разом із сигналами (коли сигнали інакше
# відрізають острівець землі й finish.py ставить дротяну перемичку WG)
python -I "$T/dsn_prep.py" p0.dsn route_in.dsn ${PCB_GND_FIRST:+gnd}
[ -n "${PCB_DSN_HOOK:-}" ] && python "$PCB_DSN_HOOK" route_in.dsn
# з хуком dsn_hv_fix — доріжки HV після кожного імпорту SES повертаються з вхідної плати (restore_hv.py)
[ -n "${PCB_DSN_HOOK:-}" ] && export PCB_RESTORE_HV_FROM="$(cygpath -m "$(realpath p0.kicad_pcb)")"
"$J" -jar "$JAR" -de route_in.dsn -do route_out.ses -mp $MP --gui.enabled=false $FRX > fr.log 2>&1 || true
echo "сигнали: $(grep -o 'final score: [0-9.]* ([0-9]* unrouted' fr.log | tail -1)"
"$K/python.exe" "$T/import_ses.py" p0.kicad_pcb route_out.ses r1s.kicad_pcb 2>&1 | grep -v leak
"$K/python.exe" "$T/export_dsn.py" r1s.kicad_pcb r1s.dsn 2>&1 | grep -v leak
python -I "$T/dsn_prep.py" r1s.dsn route_in2.dsn gnd
[ -n "${PCB_DSN_HOOK:-}" ] && python "$PCB_DSN_HOOK" route_in2.dsn
"$J" -jar "$JAR" -de route_in2.dsn -do route_out2.ses -mp $MP --gui.enabled=false $FRX > fr2.log 2>&1 || true
echo "GND: $(grep -o 'final score: [0-9.]* ([0-9]* unrouted' fr2.log | tail -1)"
"$K/python.exe" "$T/finish.py" r1s.kicad_pcb route_out2.ses r2.kicad_pcb 2>&1 | grep -v leak
[ -f p0.kicad_pro ] && cp p0.kicad_pro r2.kicad_pro
"$K/kicad-cli.exe" pcb drc --format json --severity-all -o drc.json r2.kicad_pcb > /dev/null 2>&1 || true
python -I "$T/drc_summary.py" drc.json
# написи шовкографії на перехідних — DRC KiCad їх не бачить (перехідні під маскою)
"$K/python.exe" "$T/silk_via_check.py" r2.kicad_pcb 2>&1 | grep -v leak || true
cp r2.kicad_pcb "$OUT"
echo "готово: $OUT (проміжні файли — $W)"
