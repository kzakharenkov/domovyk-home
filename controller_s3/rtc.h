// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef RTC_MANAGER_H
#define RTC_MANAGER_H

#include <Arduino.h>

bool rtcInit(uint8_t sda = 21, uint8_t scl = 19);
bool rtcLoadToSystem();              // зчитати з RTC і встановити системний час
bool rtcSaveFromSystem();            // записати системний час в RTC
bool rtcHasValidTime();              // перевірка валідності часу в чіпі
void rtcPeriodicSync();     // викликати в loop()

#endif
