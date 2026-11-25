// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef VSCONTROL
#define VSCONTROL
#include "measurement.h"
#include <Arduino.h>
struct ValueState {
    uint32_t key = 0;
    uint32_t alertKey= 0;
    float hlimit = 0;
    float llimit = 0;
    bool enabled;
    uint32_t appHash = 0;
    uint32_t outKey = 0;   // необов'язковий вихід (controls.output): повторює тривогу
    bool invert = false;   // preset.invert: у тривозі — 0, у нормі — 1
    int8_t alarm = -1;     // останній стан для виходу: -1 — ще не оцінено після старту
};

extern bool ValueStateDirty;

void loadValueStateKeys();
void processValueStateLogic();
bool handleValueStates(JsonObject app, Print& out, bool& firstField);
void ensureValueStatesLoaded();

#endif
