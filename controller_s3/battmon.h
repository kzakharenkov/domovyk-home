// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef BATTMON_H
#define BATTMON_H
#include <Arduino.h>

// Батареї бездротових датчиків (1.1.98). Пристрій у /devices.json з порогом "battThr" (В) — напругу
// датчик шле параметром val1. Нижче порогу: повідомлення в Telegram раз на добу (знову — після заміни,
// коли напруга піднялась вище порогу) і лічильник для червоної батарейки на головній (/api/info → battLow)

void battMonTick();              // з головного циклу; сам вирішує, коли перевіряти
void battMonInvalidate();        // devices.json змінився — перечитати список
uint8_t battMonLowCount();       // скільки пристроїв нижче порогу зараз

#endif
