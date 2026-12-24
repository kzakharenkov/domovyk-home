// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DS
#define DS
#include <Arduino.h>

#define DS_DEFINED

extern float temperature;

void t_conversion_start(int pin);
bool readTemperature18b20(int pin, float *t);
void hangleDsSensor();

// Датчик подій (VER3): виносний DS18B20 на J3 — живлення, один вимір за пробудження, NAN без сенсора
void sensorBegin();
float sensorTemperature();
void sensorEnd();
uint8_t leakSensorState();   // SENSOR_LEAK: 1 — вода є (більшість зчитувань за пробудження)
#endif
