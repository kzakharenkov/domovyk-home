// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef KEYS_H
#define KEYS_H
#include <Arduino.h>
#include "config.h"

// Ключниця (VER3, SENSOR_KIND == SENSOR_KEYS). Стан гачків читає sensorBegin() (ds.h) ще до радіо
#if defined(VER3) && SENSOR_KIND == SENSOR_KEYS
#define KEYS_DEFINED

uint8_t keysMask();     // біти «ключ на гачку» → val0
float keysSlots();      // біти зайнятих слотів (+KEY_NO_ROOM) → val2

#if KEYS_SOURCE == KEYS_DS18B20
void keysFreeRequest(uint8_t bits);   // CMD_KEY_FREE з контролера (callback ESP-NOW — лише позначка)
void keysLoop();                      // у loop(): звільнити слоти й записати EEPROM
#else
inline void keysLoop() {}
#endif
#endif

#endif
