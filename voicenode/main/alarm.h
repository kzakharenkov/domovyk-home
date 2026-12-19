// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "cJSON.h"
#include "esp_err.h"

// Будильник на самій ноді: до ALARM_MAX (config.h), разові й за днями тижня, у /cfg/config.json.
// Дзвонить за годинником ноди (SNTP / час контролера); пропущений через перезавантаження — лише
// якщо запізнення ≤ ALARM_LATE_S. Звук — синтезовані арфа (глісандо) і дзвіночки по черзі,
// фразами з паузами ALARM_GAP_MS («Клавдія, вимкни / відклади» чути й під час мелодії); гучність
// наростає від 5 % до alarmVolume за ALARM_RAMP_S; без реакції — тиша через ALARM_RING_S.
// Поки Клавдія слухає чи відповідає — будильник чекає (і час дзвінка не йде).

#define ALARM_LATE_S     600
#define ALARM_RING_S     120
#define ALARM_RAMP_S     90
#define ALARM_GAP_MS     3000
#define ALARM_SNOOZE_MIN 10

esp_err_t alarmInit(void);

bool alarmRinging(void);
bool alarmAnyEnabled(void);      // заведено хоч один (значок на дисплеї)
time_t alarmNext(void);          // коли задзвонить найближчий (UTC; 0 — жодного), з відкладеним
void alarmRingNow(void);         // задзвонити зараз (консоль: перевірка звуку)
void alarmChime(int volume);     // короткий сигнал нагадування (блокує ~1,6 с); гучність не повертає
int alarmVolumeCfg(void);        // гучність будильника з налаштувань

// Стан для ШІ: «Будильники: b1 07:30 пн–пт; …» і «Будильник зараз дзвонить» (у out, рядок)
void alarmDescribe(char *out, size_t size);

// Дії ШІ: alarm_set, alarm_in, alarm_off, alarm_stop, alarm_snooze, alarm_volume.
// false — не дія будильника (handled = false) або помилка (msg — чому)
bool alarmAction(const cJSON *action, bool *handled, char *msg, size_t msgSize);
