// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include "esp_err.h"

// Годинник у спальні: SSD1306 128×64 по I2C (SDA 8, SCL 9, 3,3 В).
// Жовта смуга (нижні 16 рядків кадру двоколірного модуля) — значки тривог контролера (як червоні
// іконки в хедері index) і мікрофон,
// поки Клавдія слухає; синя частина (48 рядків) — цифровий годинник (ГГ:ХХ).
// Час — SNTP (Київ, літній/зимовий), поки його немає — з контролера. Вночі (межі з контролера,
// типово 23–8) — мінімальна яскравість; раз на хвилину зсув на 1–2 px проти вигорання OLED.

#define DISP_PIN_SDA  8
#define DISP_PIN_SCL  9

esp_err_t displayInit(void);

// Зараз нічний період (межі ночі з контролера) — яскравість brightNight, інакше brightDay
bool displayIsNight(void);

// Яскравість 0–100 зараз (сторінка «Швидко») — до найближчої зміни дня й ночі; налаштування не змінює
void displayBrightNow(int level);
// Яка яскравість діє зараз (з урахуванням тимчасової)
int displayBrightCurrent(void);
