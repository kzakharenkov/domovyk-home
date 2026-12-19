# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov, Mykhailo Virych
"""Набір звуків SD-картки для публікації: синтезований сигнал уваги + голосова фраза.

  python tools/audio/make_sounds.py <тека з голосом> [<вихідна тека>]

Голос — WAV 16 кГц моно, озвучений voicenode/tools/tts_wav.py (Gemini, голос Клавдії); фрази — FILES нижче.
Сигнали уваги синтезуються тут (дзвін із гармоніками й затуханням), тож права на них — проєкту:
  alert — три тони вниз двічі (тривога), ok — три тони вгору (повернення в норму, завершено),
  event — м'який дво-тон (подія: кіт, машина).
Вихід — WAV 16 кГц моно 16 біт, як чекає прошивка (типово sd-template/audio/).
"""
import os
import sys
import wave

import numpy as np

RATE = 16000
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FILES = {   # файл: (категорія, фраза — для README)
    "NOTIFY_NO_MAINS":            ("alert", "Увага! Зникла напруга в мережі."),
    "NOTIFY_UZO":                 ("alert", "Увага! Спрацювало УЗО."),
    "NOTIFY_BAT_LOW":             ("alert", "Увага! Низький заряд батареї інвертора."),
    "NOTIFY_BOILER_PRESSURE_LOW": ("alert", "Увага! Низький тиск у котлі."),
    "NOTIFY_BOILER_TEMP_HIGH":    ("alert", "Увага! Температура котла вища за норму."),
    "NOTIFY_PUMP_OVERRUN":        ("alert", "Увага! Насос працює надто довго."),
    "MAINS_RECOVER":              ("ok",    "Світло повернулося. Напругу в мережі відновлено."),
    "AIRING_DONE":                ("ok",    "Провітрювання завершено. Можна закривати вікно."),
    "car_complete":               ("ok",    "Зарядку машини завершено."),
    "charge_complete":            ("ok",    "Зарядку батареї завершено."),
    "BOOT":                       ("ok",    "Контролер увімкнувся. Усе працює."),
    "NOTIFY_CAT":                 ("event", "Кіт прийшов. Відчиніть йому вікно."),
    "carhome":                    ("event", "Машина приїхала."),
}

# Англійський набір (sd-template/audio/en/ → SD audio/en/; контролер бере його за налаштуванням «Мова»)
FILES_EN = {
    "NOTIFY_NO_MAINS":            "Attention! Mains power is off.",
    "NOTIFY_UZO":                 "Attention! The RCD has tripped.",
    "NOTIFY_BAT_LOW":             "Attention! The inverter battery is low.",
    "NOTIFY_BOILER_PRESSURE_LOW": "Attention! Low boiler pressure.",
    "NOTIFY_BOILER_TEMP_HIGH":    "Attention! The boiler temperature is too high.",
    "NOTIFY_PUMP_OVERRUN":        "Attention! The pump has been running too long.",
    "MAINS_RECOVER":              "Power is back. Mains voltage restored.",
    "AIRING_DONE":                "Airing finished. You can close the window.",
    "car_complete":               "Car charging complete.",
    "charge_complete":            "Battery charging complete.",
    "BOOT":                       "The controller is on. Everything works.",
    "NOTIFY_CAT":                 "The cat is back. Open the window.",
    "carhome":                    "The car is home.",
}


def bell(freq, dur, amp=1.0, decay=4.0):
    """Дзвін: основний тон + негармонійні обертони, як у металевої пластини, з експоненційним затуханням."""
    t = np.arange(int(dur * RATE)) / RATE
    partials = [(1.0, 1.0), (2.0, 0.45), (2.76, 0.25), (5.4, 0.08)]
    s = sum(a * np.sin(2 * np.pi * freq * k * t) for k, a in partials)
    env = np.exp(-decay * t) * np.minimum(1.0, t / 0.004)      # м'яка атака 4 мс
    return amp * s * env


def seq(notes, step, tail=0.9):
    total = int((step * (len(notes) - 1) + tail) * RATE)
    out = np.zeros(total)
    for i, f in enumerate(notes):
        b = bell(f, tail)
        st = int(i * step * RATE)
        out[st:st + len(b)] += b[:total - st]
    return out


def chime(kind):
    if kind == "alert":      # E6-C6-A5, двічі — тривожно, але не різко
        one = seq([1318.5, 1046.5, 880.0], 0.17, 0.6)
        gap = np.zeros(int(0.12 * RATE))
        return np.concatenate([one, gap, one])
    if kind == "ok":         # C6-E6-G6 вгору — «готово»
        return seq([1046.5, 1318.5, 1568.0], 0.15, 1.0)
    return seq([1568.0, 1174.7], 0.32, 1.2)   # event: G6-D6, «дінь-дон»


def read_wav(path):
    with wave.open(path) as w:
        assert w.getnchannels() == 1 and w.getsampwidth() == 2 and w.getframerate() == RATE, path
        return np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16).astype(np.float64) / 32768.0


def norm(x, peak):
    m = np.max(np.abs(x)) or 1.0
    return x * (peak / m)


def main():
    if len(sys.argv) < 2:
        print(__doc__); sys.exit(2)
    vdir = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "sd-template", "audio")
    os.makedirs(out, exist_ok=True)
    for name, (kind, _) in FILES.items():
        src = os.path.join(vdir, name + ".wav")
        if not os.path.exists(src):   # ще не озвучено (напр. ліміт синтезу) — контролер візьме основний звук
            print("%-28s пропущено: немає %s" % (name, src))
            continue
        voice = norm(read_wav(src), 0.89)          # ~ -1 дБ
        sig = norm(chime(kind), 0.5)                                            # сигнал тихіший за голос
        x = np.concatenate([np.zeros(int(0.05 * RATE)), sig, np.zeros(int(0.25 * RATE)), voice, np.zeros(int(0.2 * RATE))])
        pcm = (np.clip(x, -1, 1) * 32767).astype(np.int16)
        with wave.open(os.path.join(out, name + ".wav"), "wb") as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(RATE); w.writeframes(pcm.tobytes())
        print("%-28s %-5s %.1f с" % (name, kind, len(pcm) / RATE))


if __name__ == "__main__":
    main()
