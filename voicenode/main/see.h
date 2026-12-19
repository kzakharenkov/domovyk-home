// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// Що бачить Клавдія: для кожного застосунку й розкладу контролера — рівень доступу (сторінка ноди
// «Що бачить Клавдія», файл /cfg/see.json). Прихований не йде в запит до ШІ взагалі — менше токенів;
// «бачить» — лише стан, без переліку дій; «керує» — як раніше.
// Поки сторінку жодного разу не зберігали — усе «керує» (як до появи сторінки); після — нове на
// контролері, чого ще немає в списку, за замовчуванням «бачить».

typedef enum { SEE_HIDDEN = 0, SEE_VIEW = 1, SEE_CONTROL = 2 } SeeLevel;

esp_err_t seeInit(void);

// Ключ елемента: контролер (номер у списку) + id застосунку або "s<id>" розкладу
uint32_t seeKey(int ctl, const char *id);
SeeLevel seeLevel(uint32_t key);
bool seeWeather(void);        // прогноз погоди в запитах (коли фраза про погоду / брифінг)

// Зміни зі сторінки: почати набір, задати рівні, зберегти (одним файлом; з задачі httpd)
void seeBegin(bool weather);
void seeSet(uint32_t key, SeeLevel lv);
esp_err_t seeCommit(void);
