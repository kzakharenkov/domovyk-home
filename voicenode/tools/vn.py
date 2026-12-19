# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Консоль voicenode через COM6: python vn.py <секунд слухати> [команда ...]
# Команди надсилаються по черзі, далі — слухаємо вказаний час і друкуємо все, що прийшло.
import sys, time, serial

PORT = 'COM6'
listen = float(sys.argv[1])
cmds = sys.argv[2:]

def openPort():
    while True:
        try:
            p = serial.Serial()
            p.port = PORT; p.baudrate = 115200; p.timeout = 0.2
            p.dtr = False; p.rts = False
            p.open()
            return p
        except Exception:
            time.sleep(0.2)

p = openPort()
buf = b''

def pump(sec):
    global p, buf
    t0 = time.time()
    while time.time() - t0 < sec:
        try:
            b = p.read(4096)
            if b: buf += b
        except Exception:
            try: p.close()
            except Exception: pass
            p = openPort()

pump(0.5)
for c in cmds:
    data = (c + '\r\n').encode('utf-8')
    for i in range(0, len(data), 48):      # приймальний буфер USB плати ~256 Б — порціями
        p.write(data[i:i + 48])
        time.sleep(0.02)
    pump(1.5)
pump(listen)
p.close()
sys.stdout.buffer.write(buf.replace(b'\r', b''))
