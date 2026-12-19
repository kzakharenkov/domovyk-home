// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef IO
#define IO
#include <Arduino.h>
#include "config.h"

extern bool relayState;

void init_relay();
void setRelay();
void power_control(int state);
uint8_t getEventState();
void power_off();
#ifdef VER3
void quickWakeCheck();          // на старті: чи це швидкий перезапуск після власного вимкнення
bool quickWakeSuppressed();     // зациклення — без радіо, одразу вимкнутись
float batteryVoltage();         // напруга батареї, В (ADC через R24/R25)
#endif

#endif
