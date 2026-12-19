// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <ArduinoJson.h>

#define SOLAR_INTERVAL 60000

struct solarState {
    uint32_t appHash = 0;
    uint32_t tkey = 0;
    uint32_t ckey = 0;
    float max_ref_current = 0;
    float design_power = 0;
    bool enabled = false;
  
};

void ensuresolarStatesLoaded();
void loadsolarStatesKeys();
struct solarState* findsolarState(const char* id);
void processsolarStateLogic();
float calculatePower(float measured_current, solarState st);
bool handlesolarStates(JsonObject app, Print& out, bool& firstField);

extern bool solarStateDirty;
