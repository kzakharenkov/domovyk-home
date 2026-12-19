// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

int Get_networks();

// Перевірка, що мережа справді жива, а не лише «Wi-Fi підключено» (06.12: WiFi.status() був
// WL_CONNECTED, а контролер 19 хв не відповідав навіть на ARP). Раз на 30 с — ping роутера сирим
// сокетом прямо з циклу (без окремої задачі: esp_ping з задачею коштував ~4 КБ). 6 невдач поспіль
// (~3 хв) — перепідключення Wi-Fi, ще 6 після нього — рестарт. Поки роутер жодного разу не відповів
// (ping заборонено), нічого не робить. Викликати в NORMAL_MODE.
void netCheckTick();
