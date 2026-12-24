// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "cJSON.h"

// Клієнт контролерів розумного будинку (HTTP у домашній мережі, без PIN — як сторінка index).
// Головний — ctrlUrl з налаштувань, решта — з його /api/controllers. Знімок стану:
// /api/apps/status (застосунки зі значеннями), /api/apps/list (налаштування preset),
// /api/apps/ctrlcache (увімкнено/вимкнено), /api/scheduler/list; каталог типів — /api/apps/catalog.

esp_err_t ctrlInit(void);

// Оновити стан зараз (на WAKE — поки людина говорить); не блокує
void ctrlRefresh(void);

// Дочекатися оновлення, запущеного останнім ctrlRefresh(); false — не встигло (лишається кеш)
bool ctrlWaitFresh(int timeoutMs);

// Опис для ШІ: незмінна частина (застосунки, що з ними можна, розклади) і поточний стан.
// Видає короткі ідентифікатори a1…, s1…, за якими потім виконуються дії.
// Рядки — PSRAM, звільняти free. false — немає даних жодного контролера.
// withWeather — додати прогноз погоди (~550 токенів): лише коли фраза про погоду (ctrlAboutWeather);
// withActions — перелік дій і налаштувань (для команди; на запитання — без нього, менше токенів).
// Приховані на сторінці «Що бачить Клавдія» — пропускаються; «лише бачить» — без дій.
bool ctrlDescribe(char **fixedPart, char **statePart, bool withWeather, bool withActions);
// Перелік усіх застосунків і розкладів для сторінки «Що бачить Клавдія» (під блокуванням знімка)
typedef void (*CtrlSeeCb)(void *ctx, uint32_t key, const char *ctlName, const char *label, const char *kind);
void ctrlSeeList(CtrlSeeCb cb, void *ctx);

// Фраза стосується погоди (за ключовими словами): тоді ШІ отримує прогноз
bool ctrlAboutWeather(const char *text);

// Підказка для Whisper — назви застосунків
void ctrlWhisperHint(char *out, size_t size);

// Перевірити й виконати одну дію з відповіді ШІ. dry — лише описати, нічого не надсилати.
// msg — людський опис зробленого або причини відмови.
bool ctrlExecute(const cJSON *action, bool dry, char *msg, size_t msgSize);
// Черга команд (1.2.16): контролер зайнятий — дія стає в чергу й повторюється у фоні до 30 с, ctrlExecute
// повертає true. ctrlTurnBegin — перед діями однієї фрази, ctrlTurnQueued — скільки з них у черзі.
void ctrlTurnBegin(void);
int ctrlTurnQueued(void);

// Текст у чат Telegram контролера (POST /api/tg/send, з 2.0.4): до 1000 символів. Повертає HTTP-код
// (200 — у черзі контролера; 404 — старий контролер; 429/503 — частота, немає Telegram, черга), -1 — без зв'язку
int ctrlNotifyAck(void);   // «прийнято»: POST /api/notify/ack {all:true}; HTTP-код або -1
int ctrlTgSend(const char *text);

// Історія значення застосунку з журналу контролера: дія ШІ {"do":"history","app":"aN",
// "stat":"at|min|max|avg","from":"РРРР-ММ-ДД ГГ:ХХ","to":…}; value — значення, when — його час
bool ctrlHistory(const cJSON *action, double *value, time_t *when, char *msg, size_t msgSize);

// Консоль: що бачить ШІ
void ctrlPrint(void);

// Тривоги для дисплея — як червоні іконки в хедері index (WARN): назви іконок FontAwesome без
// «fa-» (car, door-open…). Повертає кількість (може бути більше за max — заповнено перші max)
#define CTRL_ICON_MAX 32
int ctrlAlerts(char icons[][CTRL_ICON_MAX], int max);
// Ті самі тривоги назвами застосунків (сторінка Клавдії; під блокуванням знімка)
typedef void (*CtrlAlertCb)(void *ctx, const char *label);
void ctrlAlertList(CtrlAlertCb cb, void *ctx);
// Головний контролер відповідав за останні ~1,5 хв
bool ctrlOnline(void);

// Час і межі ночі з контролера (localtime); false — ще немає знімка
bool ctrlLocalTime(int64_t *utc, int *nightStart, int *nightEnd);
