// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef CAR_CHARGE
#define CAR_CHARGE
#include <Arduino.h>
#include <ArduinoJson.h>

#define CHARGER_PROCESS_INTERVAL 60000
#define GRID_STABILIZATION_DELAY_MS 300000UL // 5 хв
#define START_RETRY_INTERVAL_MS     120000UL // 2 хв

extern bool chargerStatesDirty;

struct chargerState
{
    uint32_t appHash = 0;
    uint32_t alertKey= 0;
    uint32_t keyv = 0;
    uint32_t keyp = 0;
    uint32_t keyt = 0;

    uint32_t control = 0;

    char name[32];

    float battery_kwh = 0;
    bool enabled;
    // =====================================================
    // SOC
    // =====================================================

    float CurrentSOC = 0;

    unsigned long lastSocUpdateMs = 0;

    float ForecastETAHours = 0;

    // =====================================================
    // CHARGER LOGIC
    // =====================================================

    bool active = false;

    unsigned long startMs = 0;

    unsigned long lastStartAttemptMs = 0;

    unsigned long inhibitStartUntil = 0;

    uint8_t prev_state = 0;
};
void ensurechargerStatesLoaded();
void loadChargerKeys();
void startCharging(uint32_t key);
void stopCharging(uint32_t key);
chargerState* findChargerState(uint32_t hash);
bool handleChargerSetting(JsonObject app, JsonObject settings);
bool handleCharger(JsonObject app, Print& out, bool& first);
void processChargerLogic();
#endif
