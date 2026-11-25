// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef IO
#define IO
#include "measurement.h"
#include <Arduino.h>
#define ONBOARD_LED 2
#define STATUS_LED ONBOARD_LED
#define ERROR_LED 12
void setupStatusLed();
bool delayElapsed(unsigned long start, unsigned long interval);
void blinkLed(unsigned long intervalMs, int led);
void setupmainsdetector();
#endif
