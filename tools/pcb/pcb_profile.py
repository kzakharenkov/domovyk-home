# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Профілі виготовлення для tools/pcb. Обирається змінною PCB_PROFILE (типово fab).
# (Назва не «profile.py» — так зветься модуль стандартної бібліотеки Python.)
#   fab    — заводська двошарова: сигнали 0,25 мм, зазор 0,2 мм, рідке зшивання заливок (крок 20 мм);
#   cnc    — двошарова під фрезерування: сигнали 0,6 мм, живлення 1,0–1,2, зазор 0,4 мм, перехідні Ø2 мм (дротинка),
#            Freerouting ставить їх неохоче (cnc.rules), зшивальних отворів немає — шари з'єднують THT-пади;
#   single — одношарова під фрезерування: як cnc, але мідь лише B.Cu, верхній шар — дротяні перемички.
# Окремі параметри можна перекрити змінними PCB_SIG_W, PCB_CLR (мкм), PCB_POWER («+5V:600,+3V3:400»).
import os

PROFILES = {
    'fab':    dict(sig_w=250, clr=200, via_d=0,    power='+5V:600,+3V3:400',   stitch=20.0,
                   pour_clr=0.3, pour_min=0.25, rules=None, single=False),
    'cnc':    dict(sig_w=600, clr=400, via_d=2000, power='+5V:1200,+3V3:1000', stitch=0.0,
                   pour_clr=0.4, pour_min=0.6, rules='cnc.rules', single=False),
    'single': dict(sig_w=800, clr=400, via_d=2000, power='+5V:1200,+3V3:1000', stitch=0.0,
                   pour_clr=0.4, pour_min=0.6, rules='single.rules', single=True),
}


def get():
    name = os.environ.get('PCB_PROFILE') or ('single' if os.environ.get('PCB_SINGLE') == '1' else 'fab')
    p = dict(PROFILES[name], name=name)
    for key, env, conv in (('sig_w', 'PCB_SIG_W', int), ('clr', 'PCB_CLR', int), ('power', 'PCB_POWER', str)):
        if os.environ.get(env):
            p[key] = conv(os.environ[env])
    return p


if __name__ == '__main__':
    # для route.sh: назва файлу правил Freerouting або порожньо
    print(get()['rules'] or '')
