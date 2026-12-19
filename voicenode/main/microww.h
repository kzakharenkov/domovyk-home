// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Власне слово активації (microWakeWord, модель models/klavdia.tflite, вшита в прошивку).
// Звук — сирий мікрофон 16 кГц (той самий, що йде в AFE); ознаки — microfrontend з тими самими
// параметрами, що й під час тренування; модель потокова: 3 кадри по 10 мс за виклик.

#define MICROWW_NAME "klavdia"

esp_err_t microwwInit(float cutoff);

// Подати відліки (з feedTask); копіюються в буфер, обробка — в окремій задачі
void microwwFeed(const int16_t *pcm, size_t samples);

// Чи спрацювало слово з останнього виклику; prob — середня ймовірність у вікні
bool microwwTakeDetection(float *prob);

// На час вікна для команди не слухати (і не накопичувати) — як disable_wakenet
void microwwPause(bool pause);

// Поки грає динамік — не слухати; після — стан обробника й моделі скидається
void microwwMute(bool mute);

void microwwSetCutoff(float cutoff);

// Діагностика: найбільша середня ймовірність з останнього виклику (і скинути)
float microwwTakeMaxProb(void);

#ifdef __cplusplus
}
#endif
