// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

// INMP441 на I2S0, 16 кГц, моно (L/R → GND — лівий слот)
#define MIC_PIN_SCK   5
#define MIC_PIN_WS    4
#define MIC_PIN_SD    6
#define MIC_RATE_HZ   16000

esp_err_t micInit(void);

// Читає samples відліків 16 біт (блокується, доки не набереться).
// shift — на скільки зсунути 32-бітний відлік INMP441 (24 біти зліва): 16 — без підсилення,
// кожна одиниця менше — +6 дБ; переповнення обрізається.
esp_err_t micRead(int16_t *out, size_t samples, int shift);

// Рівень сигналу за останню ~1 с, dBFS (оновлює micRead), без постійної складової;
// -100 — тиша або немає даних
float micLevelDbfs(void);
// Постійна складова (DC) і пік за ту саму секунду, dBFS
float micDcDbfs(void);
float micPeakDbfs(void);
// Частка відліків, що впирались у межу int16, за останню ~1 с (0..1)
float micClipRatio(void);
// Фактична частота відліків, Гц (має бути ~16000), і різниця енергії парних і непарних
// відліків, дБ (має бути ~0; десятки дБ — драйвер віддає слоти впереміш)
float micRateHz(void);
float micEvenOddDb(void);
// Частка пар сусідніх відліків, що точно однакові (має бути ~0; ~1 — кожен відлік продубльовано)
float micDupRatio(void);

// Діагностика: записати samples відліків (після зсуву) у PSRAM; результат — коли набереться
bool micCaptureStart(size_t samples);
const int16_t *micCaptureResult(size_t *samples);
void micCaptureFree(void);

// Чи вже є хоч один підсумок рівня
bool micLevelReady(void);
