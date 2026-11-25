// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include "io.h"
#include <Arduino.h>
#include "measurement.h"

void setupStatusLed() {
  pinMode(STATUS_LED, OUTPUT);
  digitalWrite(STATUS_LED, LOW);
  pinMode(ERROR_LED, OUTPUT);
  digitalWrite(ERROR_LED, LOW);
}

void setupmainsdetector() {
  pinMode(MAINS_PIN, INPUT_PULLUP);  // мережа 220 В
  pinMode(UZO_PIN, INPUT_PULLUP);    // напруга після УЗО
}

bool delayElapsed(unsigned long start, unsigned long interval) {
  return millis() - start >= interval;
}

void blinkLed(unsigned long intervalMs, int led) {
  static unsigned long lastToggle = 0;
  static bool ledState = false;
  static int prev_led;

  if (millis() - lastToggle >= intervalMs) {
    lastToggle = millis();
    ledState = !ledState;
    digitalWrite(led, ledState);
  }

  if (prev_led != led) digitalWrite(prev_led, LOW);
  prev_led = led;
}
