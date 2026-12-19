// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "sd_manager.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include "measurement.h"
#include "core.h"
#include "drivers.h"

#define ONEWIRE_NO_DIRECT_GPIO  // важливо для ESP32
#include <OneWire.h>

#include "kwsRs485.h"

TempFilter tempFilters[8];

float median(float* arr, int n)
{
  float tmp[n];
  memcpy(tmp, arr, sizeof(float) * n);
  std::sort(tmp, tmp + n);
  return tmp[n / 2];
}

float filterTemperature(uint8_t room, float value)
{
  // фізичні межі
  if (value < -20 || value > 60) return NAN;

  TempFilter& f = tempFilters[room];

  // circular buffer
  f.raw[f.index++] = value;
  if (f.index >= TEMP_WINDOW) {
    f.index = 0;
    f.filled = true;
  }

  if (!f.filled) return value;

  float med = median(f.raw, TEMP_WINDOW);

  // EMA
  const float alpha = 0.2;
  if (isnan(f.ema)) f.ema = med;
  else f.ema = alpha * med + (1 - alpha) * f.ema;

  return f.ema;
}
