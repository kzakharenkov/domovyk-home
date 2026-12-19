// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef MAINS_MON
#define MAINS_MON
#define MAINS_PIN 17   // DevKit-30 GPIO32
#define UZO_PIN 18     // DevKit-30 GPIO33
// Плата controller-s3 (на місці ліній SD перехідника): входи L2 / L3 — детектори 230 В або будь-який
// двійковий сигнал «є / немає» (LOW = є), реле сухих контактів K1 (HIGH = увімкнено, світиться D5)
#define L2_PIN 9
#define L3_PIN 4
#define RELAY_PIN 11
#define MAINS_DEBOUNCE_MS 2000
#define GPIO_READ_INTERVAL 3000
#include <Arduino.h>

float processMainsLogic();
void readGPIO();

#endif
