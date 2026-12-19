// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef TIMECONTROL
#define TIMECONTROL
#include "measurement.h"
#include "server_applications.h"
#include <Arduino.h>

struct TimeValueState {
    uint32_t appHash = 0;
    uint32_t key = 0;   
    uint32_t alertKey = 0;   
    bool active = false;
    uint32_t startTs = 0;
    int time_limit=0;
    bool enabled;
};
void ensureTimeValueStatesLoaded();
void processTimeValuesLogic();
void loadTimeValuesKeys();
bool getOverrun(TimeValueState ps);
bool handleTimeValueStates(JsonObject app, Print& out, bool& firstField);
TimeValueState* findTimeValueStateById(const char* id);

extern bool TimeValueStateDirty;
#endif
