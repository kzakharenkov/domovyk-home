// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Кеш озвучених фраз у розділі flash «ttscache» (4 МБ). Записи — по колу, кожен з початку сектора
// (4 КБ): заголовок + текст + PCM 24 кГц; сектор стирається раз за оберт кола (знос — див. README).
// Кешуються лише фрази без цифр («Увімкнула полив газону.» повторюється, «21.5 градуса» — ні).
// Читання — через відображення розділу в пам'ять; запис — окремою задачею з внутрішнім стеком
// (задачі зі стеком у PSRAM не можуть писати flash).

esp_err_t ttsCacheInit(void);

// Чи варто кешувати фразу (без цифр, не надто довга)
bool ttsCacheWorthy(const char *text);

// Знайти фразу: *pcm — у відображеному розділі (не звільняти), *samples — довжина
bool ttsCacheFind(const char *text, const int16_t **pcm, size_t *samples);

// Записати фразу (копіюється; запис — у фоні). Чи варто — вирішує той, хто кладе (ttsCacheWorthy
// або нагадування, де цифри в тексті сталі)
void ttsCachePut(const char *text, const int16_t *pcm, size_t samples);

// Виконати fn у задачі запису кешу (стек у внутрішній пам'яті — можна писати flash; задачі зі стеком
// у PSRAM не можуть). Для wakelog: окрема задача з'їдала внутрішню пам'ять, потрібну озвученню.
// false — черга повна
bool ttsCacheRunJob(void (*fn)(void));

void ttsCachePrint(void);

// Прибрати фразу з кешу (усі голоси): текст після «голос|». Повертає, скільки записів прибрано
int ttsCacheForget(const char *phrase);
