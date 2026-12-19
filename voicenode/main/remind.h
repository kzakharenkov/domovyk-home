// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

// Нагадування на самій ноді: «нагадай завтра о 13:00 подзвонити Михайлу» → о 13:00 сигнал і
// «Нагадування: Подзвонити Михайлу.» двічі (гучністю будильника), текст біжить на дисплеї.
// До REMIND_MAX разових нагадувань у /cfg/reminders.json; ті, що прозвучали, лишаються до кінця
// наступного дня («що я сьогодні мав зробити»). Фразу синтезує наперед у кеш озвучення — о 13:00 вона
// звучить і без інтернету. Пропущене через перезавантаження — після старту, якщо той самий день.
// Поки Клавдія слухає чи відповідає або дзвонить будильник — нагадування чекає.

#define REMIND_MAX        30
#define REMIND_TEXT_MAX   128     // байти UTF-8
#define REMIND_LATE_S     120     // запізнилось більше — «Пропущене нагадування о ГГ:ХХ: …»
#define REMIND_REPEAT_S   10      // пауза між двома повтореннями
#define REMIND_SHOW_S     300     // текст на дисплеї після спрацювання
#define REMIND_RETRY_S    300     // наперед синтезувати не вдалось — ще раз через стільки

esp_err_t remindInit(void);       // після configInit (LittleFS) — читає файл у задачі app_main

// Фраза про нагадування («нагад», «справ», «зробит»…) — тоді ШІ отримує повний список і календар
bool remindAbout(const char *text);

// Стан для ШІ: full — список з id (rN), днями й станом і календар тижня; інакше — лише кількість на
// сьогодні. brief — рядок найближчих на сьогодні (до 3, «і ще N») для бріфу
void remindDescribe(char *out, size_t size, bool full, bool brief);

// Дії ШІ: remind_set, remind_in, remind_off. *handled = false — не дія нагадувань.
// msg — для remind_set/remind_in: «сьогодні о 13:00 — Подзвонити Михайлу» (з неї пристрій складає
// відповідь), інакше — що зроблено або чому ні
bool remindAction(const cJSON *action, bool *handled, char *msg, size_t msgSize);

// Дисплей: текст нагадування, що спрацювало (REMIND_SHOW_S); є ще попереду сьогодні
bool remindShowText(char *out, size_t size);
bool remindAnyToday(void);

void remindPrint(void);           // консоль «rem»

// Сторінка /notes: усі нагадування за часом; видалити одне
typedef void (*RemindRowFn)(void *ctx, uint32_t id, int64_t at, bool fired, const char *text);
void remindList(RemindRowFn fn, void *ctx);
bool remindDelete(uint32_t id);
