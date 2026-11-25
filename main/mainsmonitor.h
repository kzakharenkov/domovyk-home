// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef MAINS_MON
#define MAINS_MON
#define MAINS_PIN 32
#define UZO_PIN 33
#define MAINS_DEBOUNCE_MS 2000
#define GPIO_READ_INTERVAL 3000
#include <Arduino.h>

float processMainsLogic();
void readGPIO();

#endif
