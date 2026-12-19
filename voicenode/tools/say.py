# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Текст кирилицею → консоль voicenode як «say %D0%..»: python say.py <сек> "текст" ["текст" ...]
import os
import subprocess
import sys
import urllib.parse

vn = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vn.py')
wait = sys.argv[1]
for q in sys.argv[2:]:
    subprocess.run([sys.executable, vn, wait, 'say ' + urllib.parse.quote(q, safe='')])
