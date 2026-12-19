// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "esp_err.h"

// Конвеєр: мікрофон → AFE (АРП, детектор мовлення) + слово активації («Клавдія» microWakeWord
// або WakeNet «Hi ESP») → після WAKE фраза пишеться для stt.c (Groq Whisper → ШІ → контролер).
// Пороги підхоплює сам; зміна wakeEngine — після перезавантаження.
esp_err_t recognizerStart(void);

// Прогнати еталон з розділу testpcm через конвеєр замість мікрофона
void recognizerSelfTest(float gainDb);

// Короткий стан для консолі
void recognizerPrintStatus(void);
