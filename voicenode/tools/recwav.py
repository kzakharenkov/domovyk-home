# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Запис мікрофона voicenode у WAV: python recwav.py <секунд> <вихід.wav>
# Надсилає «rec N», збирає рядки «PCM <base64>» до «PCM END» (решту логів пропускає).
import sys, time, base64, re, wave, serial

PORT = 'COM6'
sec = int(sys.argv[1])
out = sys.argv[2]

p = serial.Serial()
p.port = PORT; p.baudrate = 115200; p.timeout = 0.2
p.dtr = False; p.rts = False
p.open()
time.sleep(0.3)
p.reset_input_buffer()
p.write(f'rec {sec}\r\n'.encode())
print(f'ЗАПИС {sec} с — говоріть', flush=True)

buf = b''
t0 = time.time()
while time.time() - t0 < sec + 120:
    buf += p.read(65536)
    if b'PCM END' in buf:
        break
p.close()

text = buf.decode('utf-8', 'replace')
m = re.search(r'PCM BEGIN (\d+) (\d+)', text)
if not m:
    sys.exit('немає PCM BEGIN')
rate, n = int(m.group(1)), int(m.group(2))
pcm = b''
bad = 0
for line in text[m.end():].splitlines():
    line = line.strip()
    if not line.startswith('PCM ') or line.startswith('PCM END'):
        continue
    s = line[4:]
    try:
        chunk = base64.b64decode(s, validate=True)
    except Exception:
        bad += 1
        chunk = b'\0' * 768   # зіпсований рядок — тиша тієї ж довжини
    pcm += chunk
pcm = pcm[:n * 2]
with wave.open(out, 'wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate)
    w.writeframes(pcm)
print(f'{out}: {len(pcm)//2/rate:.1f} с з {n/rate:.1f}, зіпсованих рядків {bad}')
