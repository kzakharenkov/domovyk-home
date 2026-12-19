# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Звук голосом Клавдії у WAV: нода озвучує фрази (консоль «say -r» — окрема TTS-модель Gemini, повний
# звук), розділ ttscache вичитується через USB (esptool, ~1 хв, нода після цього перезавантажується),
# записи фраз → WAV моно 16 біт (типово 16 кГц, як «SD card/audio/*.wav»; --rate 24000 — без
# перетворення, для відео).
#
# Запуск — Python з numpy і scipy (venv %USERPROFILE%\mww_train):
#   python voicenode/tools/tts_wav.py "Провітрювання завершено. Можна закривати вікно." "SD card/audio/AIRING_DONE.wav"
#   python voicenode/tools/tts_wav.py --rate 24000 "Фраза один." a.wav "Фраза два." b.wav
# --live — озвучити через Gemini Live (стара поведінка; Live обрізає звук після першої 0,96 с).
# Фраза — до ~8 с звуку (довші кеш не бере).
import os
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
import wave
from pathlib import Path

import numpy as np
from scipy.signal import resample_poly

PORT = "COM6"
CACHE_OFF, CACHE_SIZE = 0xB10000, 0x400000      # розділ ttscache (partitions.csv)
MAGIC = 0x43535454
IDF_PY = Path(os.environ["USERPROFILE"]) / ".espressif/python_env/idf5.5_py3.13_env/Scripts/python.exe"
HERE = Path(__file__).resolve().parent


def main():
    args = sys.argv[1:]
    live = "--live" in args
    rate = 16000
    if "--rate" in args:
        i = args.index("--rate")
        rate = int(args[i + 1])
        del args[i:i + 2]
    args = [a for a in args if a != "--live"]
    pairs = list(zip(args[0::2], (Path(p) for p in args[1::2])))
    if not pairs or len(args) % 2:
        sys.exit("потрібні пари: \"фраза\" вихід.wav [\"фраза\" вихід.wav ...]")

    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    for text, _ in pairs:
        cmd = ("say " if live else "say -r ") + urllib.parse.quote(text, safe="")
        subprocess.run([str(IDF_PY), str(HERE / "vn.py"), "25", cmd], check=True, env=env)
    time.sleep(3)   # запис у кеш іде у фоні
    with tempfile.TemporaryDirectory() as tmp:
        dump = Path(tmp) / "ttscache.bin"
        subprocess.run([str(IDF_PY), "-m", "esptool", "--chip", "esp32s3", "-p", PORT, "-b", "921600",
                        "read_flash", hex(CACHE_OFF), hex(CACHE_SIZE), str(dump)], check=True)
        data = dump.read_bytes()

    # Запис кешу: заголовок 32 Б (magic, seq, hash, textLen, rate, samples, crc, 2×резерв),
    # ключ «голос|текст» (Live) або «голос#tts|текст» (окрема модель), PCM 16 біт; найновіший — з
    # найбільшим seq
    for text, out in pairs:
        best = None
        for off in range(0, len(data) - 32, 4096):
            magic, seq, _, tl, srate, samples, _ = struct.unpack_from("<IIIHHII", data, off)
            if magic != MAGIC or tl > 400:
                continue
            key = data[off + 32:off + 32 + tl].decode("utf-8", "replace")
            voice, _, phrase = key.partition("|")
            if phrase == text and voice.endswith("#tts") != live and (best is None or seq > best[0]):
                best = (seq, off, tl, srate, samples)
        if not best:
            sys.exit(f"фрази «{text}» немає в кеші — чи озвучила нода (не довша за 8 с)?")
        _, off, tl, srate, samples = best
        pcm = np.frombuffer(data, dtype="<i2", count=samples, offset=off + 32 + tl).astype(np.float64)
        if rate != srate:
            pcm = resample_poly(pcm, rate, srate)
        pcm *= 0.89 * 32767 / max(np.max(np.abs(pcm)), 1)     # до −1 дБ
        pad = np.zeros(int(rate * 0.15))                      # тиша з країв — підсилювач не «ковтає» початок
        pcm = np.concatenate([pad, pcm, pad]).astype("<i2")
        out.parent.mkdir(parents=True, exist_ok=True)
        with wave.open(str(out), "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(pcm.tobytes())
        print(f"{out}: {len(pcm) / rate:.1f} с")


main()
