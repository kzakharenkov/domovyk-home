// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "io.h"
#include <Arduino.h>
#include "measurement.h"
#include "mainsmonitor.h"   // L2_PIN, L3_PIN, RELAY_PIN

void setupStatusLed() {
  pinMode(STATUS_LED, OUTPUT);
  digitalWrite(STATUS_LED, LOW);
  pinMode(ERROR_LED, OUTPUT);
  digitalWrite(ERROR_LED, LOW);
}

void setupmainsdetector() {
  pinMode(MAINS_PIN, INPUT_PULLUP);  // мережа 220 В
  pinMode(UZO_PIN, INPUT_PULLUP);    // напруга після УЗО
  pinMode(L2_PIN, INPUT_PULLUP);     // вхід L2 (фаза або двійковий сигнал)
  pinMode(L3_PIN, INPUT_PULLUP);     // вхід L3
  // Реле вимкнене, доки HandleControlsCache не відновить збережений стан з /controls.json
  digitalWrite(RELAY_PIN, LOW);
  pinMode(RELAY_PIN, OUTPUT);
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
