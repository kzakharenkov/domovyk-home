// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "io.h"
#include <Arduino.h>
#include "mainsmonitor.h"
#include "core.h"

static uint32_t pollInterval = GPIO_READ_INTERVAL;

// Вхід L2 / L3: стан, що протримався MAINS_DEBOUNCE_MS (LOW = є напруга / сигнал)
struct DebouncedInput {
    uint8_t pin;
    bool raw;
    bool stable;
    uint32_t changedAt;
};
static DebouncedInput inL2 = { L2_PIN, false, false, 0 };
static DebouncedInput inL3 = { L3_PIN, false, false, 0 };

static float readDebounced(DebouncedInput& in, uint32_t now)
{
    bool raw = digitalRead(in.pin) == LOW;
    if (raw != in.raw) {
        in.raw = raw;
        in.changedAt = now;
    }
    if (now - in.changedAt >= MAINS_DEBOUNCE_MS) in.stable = in.raw;
    return in.stable ? 1 : 0;
}

float processMainsLogic()
{
    static bool lastMainsRaw = false;
    static bool lastRcdRaw = false;

    static uint32_t mainsChangeTime = 0;
    static uint32_t rcdChangeTime = 0;

    static bool stableMainsPresent = true;
    static bool stableRcdPresent = true;

    uint32_t now = millis();

    // raw (LOW = є напруга). На S3 — MAINS_PIN / UZO_PIN (17 / 18); GPIO32/33 тут — лінії флешу й PSRAM
    bool mainsRaw = (digitalRead(MAINS_PIN) == LOW);
    bool rcdRaw = (digitalRead(UZO_PIN) == LOW);

    // ===== debounce mains =====
    if (mainsRaw != lastMainsRaw) {
        lastMainsRaw = mainsRaw;
        mainsChangeTime = now;
    }

    if ((now - mainsChangeTime) >= MAINS_DEBOUNCE_MS) {
        // зникла мережа — лог у флеш одразу, поки є живлення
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
            uint32_t now = millis();

            // Однофазний будинок: L2/L3 просто «немає» — застосунків на них не створюють
            uint32_t keyL2 = params["l2_state"].as<uint32_t>() | 0;
            uint32_t keyL3 = params["l3_state"].as<uint32_t>() | 0;
            if (keyL2) setValue(keyL2, readDebounced(inL2, now));
            if (keyL3) setValue(keyL3, readDebounced(inL3, now));

            uint32_t key = params["mains_state"].as<uint32_t>() | 0;
            if (!key) return;

            float status = processMainsLogic();

            // ===== CACHE UPDATE =====
            setValue(key, status);
        });
}
