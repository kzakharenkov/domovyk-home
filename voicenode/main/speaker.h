// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Динамік: підсилювач MAX98357A на I2S1 (мікрофон — на I2S0).
// BCLK 15, LRC 16, DIN 17, SD 18 — підсилювач увімкнено лише на час звуку (між фразами не шипить).
// Звук 16 біт моно 24 кГц (так віддає Gemini Live); гучність — програмно, 0–100.

#define SPK_PIN_BCLK   15
#define SPK_PIN_LRC    16
#define SPK_PIN_DIN    17
#define SPK_PIN_SD     18
#define SPK_RATE_HZ    24000

typedef enum {
    SPK_BEEP_WAKE,      // «слухаю» — два висхідні тони
    SPK_BEEP_ERROR,     // помилка / немає зв'язку — два низькі
    SPK_BEEP_UNSURE,    // не зрозуміла / мови не було — низхідний
} SpkBeep;

esp_err_t spkInit(void);

// Потік: Begin — увімкнути підсилювач, Write — PCM 24 кГц (блокує, якщо буфер повний),
// End — дограти й вимкнути
void spkBegin(void);
bool spkWrite(const int16_t *pcm, size_t samples);
void spkEnd(void);

// Сигнал (не блокує довго — до ~0,3 с)
void spkBeep(SpkBeep b);

// Грає зараз або грав щойно (hangMs після кінця) — мікрофон чує динамік
bool spkActive(int hangMs);

void spkSetVolume(int volume);   // 0–100

// Діагностика: тон 440 Гц; swap — BCLK↔LRC, bits32 — 32-бітні слоти
void spkTest(bool swap, bool bits32);
