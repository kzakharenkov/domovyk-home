// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef MEASUREMENT
#define MEASUREMENT
#include <Arduino.h>
#include <ArduinoJson.h>

#define WATER_BOILER_PIN 47   // DevKit-30 GPIO4
#define TEMP_WINDOW      5

#define ROOM_COUNT 8
#define ROOMS      ROOM_COUNT

#define MAINS_PIN         17
#define UZO_PIN           18
#define MAINS_DEBOUNCE_MS 2000

struct TempFilter {
  float raw[TEMP_WINDOW];
  uint8_t index = 0;
  bool filled = false;
  float ema = NAN;
};

float median(float* arr, int n);
float filterTemperature(uint8_t room, float value);

#endif
