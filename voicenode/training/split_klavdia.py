# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Нарізка запису на окремі «Клавдія»: python split.py <запис.wav> <тека> [префікс]
# Знаходить відрізки мови за енергією, кожен — окремий WAV 16 кГц моно з полями тиші.
import sys, os, wave
import numpy as np

src, outDir = sys.argv[1], sys.argv[2]
prefix = sys.argv[3] if len(sys.argv) > 3 else os.path.splitext(os.path.basename(src))[0]
os.makedirs(outDir, exist_ok=True)

w = wave.open(src)
rate = w.getframerate()
x = np.frombuffer(w.readframes(w.getnframes()), np.int16).astype(np.float64)
x = x - np.convolve(x, np.ones(200) / 200, 'same')          # прибрати дрейф/DC

hop = rate // 100                                            # 10 мс
e = np.array([10 * np.log10(np.mean(x[i:i + hop] ** 2) + 1) for i in range(0, len(x) - hop, hop)])
floor = np.percentile(e, 20)

# Мова: вище тиші на 15 дБ; відрізки, розділені паузою < 250 мс, зливаємо
speech = e > floor + 15
segs, start = [], None
for i, s in enumerate(speech):
    if s and start is None: start = i
    if not s and start is not None:
        segs.append([start, i]); start = None
if start is not None: segs.append([start, len(speech)])
merged = []
for s in segs:
    if merged and s[0] - merged[-1][1] < 25: merged[-1][1] = s[1]
    else: merged.append(s)

kept = 0
for a, b in merged:
    dur = (b - a) / 100
    if dur < 0.3 or dur > 1.6:          # клацання / довгі фрази — пропускаємо
        print(f'  пропущено {a/100:.2f} с, {dur:.2f} с')
        continue
    pad = int(0.25 * rate)
    lo, hi = max(0, a * hop - pad), min(len(x), b * hop + pad)
    w.setpos(lo)
    seg = w.readframes(hi - lo)
    kept += 1
    with wave.open(os.path.join(outDir, f'{prefix}_{kept:03d}.wav'), 'wb') as o:
        o.setnchannels(1); o.setsampwidth(2); o.setframerate(rate); o.writeframes(seg)
print(f'{src}: відрізків {len(merged)}, збережено {kept} -> {outDir}')
