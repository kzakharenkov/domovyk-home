// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef MEASUREMENT
#define MEASUREMENT
#include <Arduino.h>
#include <ArduinoJson.h>

#define WATER_BOILER_PIN 4
#define TEMP_WINDOW      5

#define ROOM_COUNT 8
#define ROOMS      ROOM_COUNT

#define MAINS_PIN         32
#define UZO_PIN           33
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
