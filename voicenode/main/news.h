// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "esp_err.h"
#include "cJSON.h"

// Новини з RSS (налаштування newsUrls — до 3 адрес). Стрічки забирає фонова задача з низьким пріоритетом
// раз на newsMin хвилин і лише коли Клавдія вільна (не слухає, не говорить, будильник не дзвонить).
// Записи — у PSRAM, не на flash: після перезапуску стрічки просто забираються заново. До ШІ йдуть лише
// заголовки й час (~450 токенів на 20 новин), перший абзац — на «детальніше».

#define NEWS_WINDOW_H   12      // що вважається свіжим для озвучення
#define NEWS_LIST_MAX   25      // найбільше новин в одному запиті до ШІ

esp_err_t newsInit(void);

// Свіжі новини для ШІ: «n1 08:15 Заголовок · вже казала». leads: 0 — без лідів, 1 — лід лише в уже
// озвучених («детальніше про другу»), 2 — у всіх. unsaidOnly — лише ще не озвучені (бріф).
// Повертає кількість; 0 — немає (out — порожній рядок)
int newsDescribe(char *out, size_t size, int leads, bool unsaidOnly, int max);

// Позначити озвученими новини з відповіді ШІ: ["n1","n3"] — номери з останнього newsDescribe
void newsMarkSaid(const cJSON *ids);

// Кеш застарий (старший за 2 інтервали) або порожній — забрати зараз і чекати до timeoutMs.
// false — свіжих даних так і немає (тоді ШІ отримає, що є)
bool newsEnsureFresh(int timeoutMs);

// Для сторінки й консолі
typedef struct {
    int    count;        // записів у кеші
    time_t fetched;      // коли востаннє вдалося забрати (UTC), 0 — ще ні
    char   error[96];    // остання помилка ("" — немає)
} NewsStatus;
void newsGetStatus(NewsStatus *st);
void newsPrint(void);    // консоль «news»
void newsFetchNow(void); // консоль «news fetch»
