// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <OneWire.h>

#include "espnow_manager.h"
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"

static uint32_t pollInterval = DS_CONVERSION_TIME;

void t_conversion_start(int pin)
{
    OneWire ds(pin);
    ds.reset();
    ds.write(0xCC);  // Skip ROM search
    ds.write(0x44);  // start conversion, with parasite power on at the end
}

void processDsBus()
{
    static DsState state = DS_IDLE;
    static uint32_t ts = 0;

    switch (state) {

    // ===== 1. СТАРТ =====
    case DS_IDLE:
        t_conversion_start(DS_PIN);
        ts = millis();
        state = DS_CONVERTING;
        break;

    // ===== 2. ЧЕКАЄМО КОНВЕРСІЮ =====
    case DS_CONVERTING:
        if (millis() - ts < pollInterval) return;

        // читаємо всі сенсори
        readAllDsSensors();

        ts = millis();
        state = DS_WAIT_BEFORE_NEXT;
        break;

    // ===== 3. POLLING PAUSE =====
    case DS_WAIT_BEFORE_NEXT:
        if (millis() - ts < DS_SCAN_PERIOD) return;

        state = DS_IDLE;
        break;
    }
}

void readAllDsSensors()
{
    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson) {

            StaticJsonDocument<2048> doc;

            if (deserializeJson(doc, objJson)) {
                debugLog(LOG_DS, "JSON error");
                return;
            }

            const char* iface = doc["interface"] | "";
            if (strcmp(iface, "DS") != 0) return;

            debugLog(LOG_DS, "DS sensor");

            pollInterval = doc["pollInterval"] | DS_CONVERSION_TIME;

            JsonObject params = doc["params"];
            if (!params) {
                debugLog(LOG_DS, "No params!");
                return;
            }

            uint32_t key = params["temp"].as<uint32_t>() | 0;
            debugLog(LOG_DS, "KEY=%u", key);

            if (key == 0) {
                debugLog(LOG_DS, "Key missing!");
                return;
            }

            const char* addrStr = doc["addr"];
            if (!addrStr) return;

            uint8_t addr[8];
            if (!hexToBytes(addrStr, addr, 8)) return;

            debugLog(LOG_DS, " Addr: %s", addrStr);

            float temp;
            bool ok = dsReadSingle(addr, temp);

            debugLog(LOG_DS, "temperature: %.2f", temp);

            if (ok) {
                setValue(key, temp);
                debugLog(LOG_DS, "Set value: OK");
            } else {
                markFail(key);
                debugLog(LOG_DS, "DS value: Fail");
            }
        });
}

bool dsReadSingle(uint8_t addr[8], float& temp)
{
    OneWire ds(DS_PIN);

    uint8_t data[9];

    ds.reset();
    ds.select(addr);
    ds.write(0xBE);  // READ SCRATCHPAD

    for (int i = 0; i < 9; i++) {
        data[i] = ds.read();
    }

    if (OneWire::crc8(data, 8) != data[8]) {
        debugLog(LOG_DS, "DS CRC err");
        return false;
    }

    int16_t raw = (data[1] << 8) | data[0];
    temp = raw / 16.0;

    debugLog(LOG_DS, "temperature: %.2f", temp);
    return true;
}

void scanDsSensors()
{
    static OneWire ds(DS_PIN);
    static uint8_t addr[8];
    static bool active = false;

    if (!isProvisioningActive()) {
        active = false;
        return;
    }

    if (!active) {
        ds.reset_search();
        active = true;
    }

    if (!ds.search(addr)) {
        active = false;  // завершили
        return;
    }

    // перевірки
    if (OneWire::crc8(addr, 7) != addr[7]) return;
    if (addr[0] != 0x28) return;

    char addrStr[17];
    for (int i = 0; i < 8; i++) {
        sprintf(&addrStr[i * 2], "%02X", addr[i]);
    }
    addrStr[16] = '\0';

    enqueueDsCandidate(addrStr);
}
