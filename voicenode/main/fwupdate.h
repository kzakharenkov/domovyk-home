// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// Оновлення прошивки по повітрю (OTA), як у вузлів ESP-NOW: образ лежить на контролері (update.html),
// нода раз на хвилину питає /api/voice/fw/info і за запитом користувача забирає /api/voice/fw.
// Друге джерело — власна сторінка ноди під PIN (web.c: POST /ota → fwOta*).

esp_err_t fwUpdateInit(void);
void      fwUpdateCheckNow(void);      // запитати контролер одразу (консоль «ota»)
void      fwUpdatePrint(void);         // стан для консолі

// Запис образу шматками (сторінка ноди). Викликати лише із задачі з внутрішнім стеком (запис flash)
esp_err_t fwOtaBegin(size_t size);
esp_err_t fwOtaWrite(const void *data, size_t len);
esp_err_t fwOtaEnd(void);              // перевіряє образ і робить його завантажувальним
void      fwOtaAbort(void);
void      fwRestartSoon(void);         // перезапуск за ~1 с (відповідь сторінці встигає піти)
