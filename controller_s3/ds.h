// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DS
#define DS
#include <Arduino.h>
#include "measurement.h"

#define DS_PIN             WATER_BOILER_PIN
#define DS_CONVERSION_TIME 800
#define DS_SCAN_PERIOD     20000

enum DsState {
    DS_IDLE,
    DS_CONVERTING,
    DS_WAIT_BEFORE_NEXT
};

void t_conversion_start(int pin);
void processDsBus();
void readAllDsSensors();
void scanDsSensors();
bool dsReadSingle(uint8_t addr[8], float& temp);
#endif
