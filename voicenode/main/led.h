// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// Світлодіод WS2812 на платі — стан розпізнавання
typedef enum {
    LED_OFF = 0,
    LED_LISTEN,     // після слова активації — чекає команду (синій); гасить нічник
    LED_THINK,      // фраза надіслана, чекаємо відповідь (жовтий)
    LED_OK,         // текст отримано — короткий зелений спалах
    LED_ERR,        // помилка або мови не було — короткий червоний спалах
} LedState;

// pin < 0 — світлодіода немає
esp_err_t ledInit(int pin);
// Поки світить нічник, стани (крім LED_LISTEN) не показуються
void ledSet(LedState st);

// Нічник: колір r, g, b (0–255, на повну), яскравість 1–100 % (за сприйняттям), seconds — скільки світити;
// останні 2 с плавно гасне. Діє до кінця часу або до наступного слова активації (LED_LISTEN)
bool ledNight(uint8_t r, uint8_t g, uint8_t b, int percent, int seconds);
bool ledNightOn(void);
void ledNightOff(void);   // погасити нічник зараз (сторінка)
