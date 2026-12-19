# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Фраза кирилицею → консоль voicenode як «ask %D0%..»: python ask.py <сек> "фраза" ["фраза" ...]
import sys, subprocess, urllib.parse
wait = sys.argv[1]
cmds = ['ask ' + urllib.parse.quote(q, safe='') for q in sys.argv[2:]]
for c in cmds:
    subprocess.run([sys.executable, __file__.replace('ask.py', 'vn.py'), wait, c])
