# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Потоковий прогін моделі на WAV — так само, як на пристрої (microww.cc): ознаки pymicro-features,
# 3 кадри за виклик, ковзне середнє з 5. Друкує спрацювання і найбільшу ймовірність щосекунди —
# еталон для звірки з «MWW макс» / «WAKE» у консолі.
#   venv\Scripts\python.exe stream_test.py model.tflite record.wav [поріг]
import sys
import wave
import numpy as np
from pymicro_features import MicroFrontend
from ai_edge_litert.interpreter import Interpreter

model, wav = sys.argv[1], sys.argv[2]
cutoff = float(sys.argv[3]) if len(sys.argv) > 3 else 0.97

w = wave.open(wav)
assert w.getframerate() == 16000 and w.getsampwidth() == 2
pcm = w.readframes(w.getnframes())

it = Interpreter(model_path=model)
it.allocate_tensors()
inp, out = it.get_input_details()[0], it.get_output_details()[0]
inScale, inZero = inp['quantization']
outScale, outZero = out['quantization']

fe = MicroFrontend()
frames, window, ignore = [], [0.0] * 5, 5
secMax, t = 0.0, 0
for off in range(0, len(pcm) - 320, 320):
    r = fe.process_samples(pcm[off:off + 320])
    if len(r.features) != 40:
        continue
    q = np.clip(np.round(np.array(r.features) / inScale) + inZero, -128, 127).astype(np.int8)
    frames.append(q)
    if len(frames) < 3:
        continue
    it.set_tensor(inp['index'], np.array(frames, dtype=np.int8)[None])
    frames = []
    it.invoke()
    p = (int(it.get_tensor(out['index'])[0][0]) - outZero) * outScale
    window = window[1:] + [p]
    avg = sum(window) / 5
    sec = off / 32000
    if ignore > 0:
        ignore -= 1
    else:
        secMax = max(secMax, avg)
        if avg > cutoff:
            print(f'{sec:6.2f} с  WAKE p={avg:.3f}')
            window, ignore = [0.0] * 5, 40
    if int(sec) != t:
        print(f'{t:4d} с  макс {secMax:.3f}')
        t, secMax = int(sec), 0.0
