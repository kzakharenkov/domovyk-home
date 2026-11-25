// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef DS
#define DS
#include <Arduino.h>

#define DS_DEFINED

extern float temperature;

void t_conversion_start(int pin);
bool readTemperature18b20(int pin, float *t);
void hangleDsSensor();
#endif
