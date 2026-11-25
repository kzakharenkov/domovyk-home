// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include "io.h"
#include <Arduino.h>
#include "mainsmonitor.h"
#include "core.h"

static uint32_t pollInterval = GPIO_READ_INTERVAL;

float processMainsLogic()
{
    static bool lastMainsRaw = false;
    static bool lastRcdRaw = false;

    static uint32_t mainsChangeTime = 0;
    static uint32_t rcdChangeTime = 0;

    static bool stableMainsPresent = true;
    static bool stableRcdPresent = true;

    uint32_t now = millis();

    // raw (LOW = є напруга)
    bool mainsRaw = (digitalRead(32) == LOW);
    bool rcdRaw = (digitalRead(33) == LOW);

    // ===== debounce mains =====
    if (mainsRaw != lastMainsRaw) {
        lastMainsRaw = mainsRaw;
        mainsChangeTime = now;
    }

    if ((now - mainsChangeTime) >= MAINS_DEBOUNCE_MS) {
        // зникла мережа — лог на SD одразу, поки є живлення
        if (stableMainsPresent && !lastMainsRaw)
            debugLogRequestFlush();
        stableMainsPresent = lastMainsRaw;
    }

    // ===== debounce RCD =====
    if (rcdRaw != lastRcdRaw) {
        lastRcdRaw = rcdRaw;
        rcdChangeTime = now;
    }

    if ((now - rcdChangeTime) >= MAINS_DEBOUNCE_MS) {
        stableRcdPresent = lastRcdRaw;
    }

    // ===== STATUS =====
    float status = -1;

    if (stableMainsPresent && stableRcdPresent) {
        status = 0;  // OK
    }
    else if (!stableMainsPresent) {
        status = 1;  // немає мережі
    }
    else if (stableMainsPresent && !stableRcdPresent) {
        status = 2;  // УЗО впало
    }

    return status;
}

void readGPIO()
{
    static uint32_t lastRun = 0;

    if (millis() - lastRun < pollInterval) return;
    lastRun = millis();

    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson) {

            StaticJsonDocument<1024> doc;
            if (deserializeJson(doc, objJson)) return;

            if (strcmp(doc["interface"], "GPIO") != 0) {
                return;
            }

            JsonObject params = doc["params"];
            if (!params) {
                return;
            }

            pollInterval = doc["pollInterval"] | GPIO_READ_INTERVAL;
            uint32_t key = params["mains_state"].as<uint32_t>() | 0;
            if (!key) return;

            float status = processMainsLogic();

            // ===== CACHE UPDATE =====
            setValue(key, status);
        });
}
