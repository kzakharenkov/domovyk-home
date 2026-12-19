# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Слухає порт і друкує лог ROM ESP8266 (74880 бод) після скидання.
#   bootlog.py COM3                 — слухати 180 с
#   bootlog.py COM3 --wait-download — завершитись з кодом 0, щойно з'явиться boot mode:(1,…)
#                                     (режим завантажувача), 2 — якщо не дочекались
# boot mode:(1,x) — завантажувач UART (GPIO0 = LOW у момент скидання),
# boot mode:(3,x) — звичайний старт із flash (GPIO0 був HIGH).
# Запускати Python-ом ядра esp8266 (у ньому є pyserial), див. README.md.
import io
import os
import sys
import time

CORE = os.environ.get('ESP8266_CORE_VER', '3.1.2')
sys.path.insert(0, os.path.join(os.environ['LOCALAPPDATA'], 'Arduino15', 'packages', 'esp8266',
                                'hardware', 'esp8266', CORE, 'tools', 'pyserial'))
import serial

sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8', errors='replace')
port = sys.argv[1] if len(sys.argv) > 1 else 'COM3'
waitDownload = '--wait-download' in sys.argv
timeout = 240 if waitDownload else 180

p = serial.Serial(port, 74880, timeout=0.2)
p.dtr = False
p.rts = False
buf = ''
end = time.time() + timeout
while time.time() < end:
    d = p.read(256)
    if not d:
        continue
    t = d.decode('latin1')
    buf += t
    sys.stdout.write(t)
    sys.stdout.flush()
    if waitDownload and 'boot mode:(1' in buf:
        time.sleep(0.3)
        p.close()
        print('\n== РЕЖИМ ЗАВАНТАЖУВАЧА ==')
        sys.exit(0)
    if len(buf) > 4000:
        buf = buf[-500:]
p.close()
if waitDownload:
    print('\n== НЕ ДОЧЕКАЛИСЬ boot mode:(1,…) ==')
    sys.exit(2)
