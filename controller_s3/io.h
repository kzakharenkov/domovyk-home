// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef IO
#define IO
#include "measurement.h"
#include <Arduino.h>
#define ONBOARD_LED 21          // ESP32-S3 через перехідник: D1 на перехіднику
#define STATUS_LED ONBOARD_LED
#define ERROR_LED 10            // DevKit-30 GPIO12
void setupStatusLed();
bool delayElapsed(unsigned long start, unsigned long interval);
void blinkLed(unsigned long intervalMs, int led);
void setupmainsdetector();
#endif
