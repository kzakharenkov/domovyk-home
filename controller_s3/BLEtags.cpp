// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include "measurement.h"
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"

extern bool otaAuthorized;

#define SCAN_INTERVAL     15000    // вікно перевірки мітки за замовчуванням
#define SCAN_TICK         5000     // як часто розбираємо результати скану
#define TAGS_RELOAD_MS    60000    // перечитування списку міток із devices.json
#define MAX_BLE_TAGS      8

static NimBLEScan* pPresenceScan = nullptr;
static bool blePresenceStarted = false;
// Коли скан міток (пере)запущено: вікно, коротше за pollInterval мітки, не дає права
// вважати мітку відсутньою — інакше кожна пауза на BMS дає хибне «зникла»
static uint32_t presenceScanStartMs = 0;

// Мітки присутності (devicetype 103) — кеш у ОЗП, щоб не читати devices.json щотику
struct BleTagState
{
    char     addr[18];          // "AA:BB:CC:DD:EE:FF", верхній регістр
    uint32_t key;               // ключ параметра status
    uint32_t pollMs;            // вікно перевірки
    uint32_t absentMs;          // скільки не чути мітку, перш ніж почати згасання (0 — одразу)
    uint32_t lastSeen;          // millis() останнього пакета, 0 — ще не чули
    uint32_t since;             // коли мітку взято під нагляд (відлік після рестарту)
    uint32_t lastCheck;
};

static BleTagState bleTags[MAX_BLE_TAGS];
static uint8_t bleTagCount = 0;
static uint32_t bleTagsLoadedAt = 0;
static bool bleTagsLoaded = false;

// =====================================================
// START BACKGROUND SCAN
// =====================================================


static void startBlePresenceScanner()
{
    pPresenceScan = NimBLEDevice::getScan();

    if (!pPresenceScan)
        return;

    // пасивний скан — coexist-friendly з Wi-Fi/ESP-NOW
    pPresenceScan->setActiveScan(false);

    // coexist friendly
    pPresenceScan->setInterval(100);
    pPresenceScan->setWindow(50);

    pPresenceScan->setMaxResults(40);

    // Фільтр дублікатів NimBLE (типово увімкнений) повідомляє пристрій лише раз за сеанс скану, а скан
    // безкінечний: після першого clearResults() мітка більше не з'являлась і ставала ABSENT. На ESP32 це
    // ховав BMS — він перезапускає скан; на S3 без BMS мітки не читались зовсім (2026-12-15)
    pPresenceScan->setDuplicateFilter(0);

    // 🔥 endless async scan
    pPresenceScan->start(0, false);

    blePresenceStarted = true;
    presenceScanStartMs = millis();

    debugLog(LOG_BLE, "presence scan started");
}

// Провізія (scanBleDevices) користується тим самим NimBLEScan і перемикає його
// в активний режим на 50 результатів — після неї скан міток стартуємо наново
void blePresenceRestart()
{
    blePresenceStarted = false;
}

// =====================================================
// TAG LIST
// =====================================================

static void loadBleTags()
{
    BleTagState fresh[MAX_BLE_TAGS];
    uint8_t n = 0;
    uint32_t now = millis();

    parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson)
    {
        if (n >= MAX_BLE_TAGS)
            return;

        StaticJsonDocument<1024> doc;

        if (deserializeJson(doc, objJson))
            return;

        if (strcmp(doc["interface"] | "", "BLE") != 0)
            return;

        if ((doc["devicetype"] | 0) != 103)
            return;

        uint32_t key = doc["params"]["status"] | 0u;

        if (!key)
            return;

        BleTagState& t = fresh[n];
        memset(&t, 0, sizeof(t));

        strlcpy(t.addr, doc["addr"] | "", sizeof(t.addr));
        for (char* c = t.addr; *c; c++) *c = toupper(*c);

        t.key = key;
        t.pollMs = doc["pollInterval"] | 0u;
        if (!t.pollMs) t.pollMs = SCAN_INTERVAL;
        t.absentMs = (doc["absentMin"] | 0u) * 60000UL;
        t.since = now;

        // стан відліку переносимо з попереднього списку
        for (uint8_t i = 0; i < bleTagCount; i++)
        {
            if (bleTags[i].key == key)
            {
                t.lastSeen = bleTags[i].lastSeen;
                t.since = bleTags[i].since;
                t.lastCheck = bleTags[i].lastCheck;
                break;
            }
        }

        n++;
    });

    memcpy(bleTags, fresh, sizeof(BleTagState) * n);
    bleTagCount = n;
    bleTagsLoadedAt = now;
    bleTagsLoaded = true;
}

// =====================================================
// SCAN RESULTS → lastSeen
// =====================================================

static void collectSightings()
{
    if (!pPresenceScan)
        return;

    NimBLEScanResults results =
        pPresenceScan->getResults();

    int count = results.getCount();
    uint32_t now = millis();

    for (int i = 0; i < count; i++)
    {
        const NimBLEAdvertisedDevice* dev =
            results.getDevice(i);

        if (!dev)
            continue;

        String found =
            String(dev->getAddress().toString().c_str());

        found.toUpperCase();

        debugLog(LOG_BLE, "found %s", found.c_str());

        for (uint8_t k = 0; k < bleTagCount; k++)
        {
            if (found == bleTags[k].addr)
            {
                bleTags[k].lastSeen = now;

                uint8_t mac[6];
                if (parseMac(bleTags[k].addr, mac))
                    linkRssi(mac, dev->getRSSI());
            }
        }
    }
}

// =====================================================
// MAIN LOOP
// =====================================================

void readBlePresence()
{
    static uint32_t lastRun = 0;

    if (isProvisioningActive()) return;
    if (otaAuthorized) return;

    // BMS зайняв радіо (connect/read) — зупиняємо presence-скан і чекаємо,
    // інакше активний скан не дає BMS ініціювати з'єднання.
    if (GetBMSstate() != BMS_IDLE)
    {
        if (blePresenceStarted)
        {
            NimBLEDevice::getScan()->stop();
            blePresenceStarted = false;
        }
        return;
    }

    // BMS вільний — можна сканувати
    if (!blePresenceStarted) startBlePresenceScanner();

    if (millis() - lastRun < SCAN_TICK)
        return;

    lastRun = millis();

    if (!bleTagsLoaded || millis() - bleTagsLoadedAt >= TAGS_RELOAD_MS)
        loadBleTags();

    collectSightings();

    uint32_t now = millis();

    for (uint8_t i = 0; i < bleTagCount; i++)
    {
        BleTagState& t = bleTags[i];

        if (now - t.lastCheck < t.pollMs)
            continue;

        t.lastCheck = now;

        bool present = t.lastSeen && (now - t.lastSeen < t.pollMs);

        // скан щойно перезапущено (після BMS/провізії) — повного вікна ще не було:
        // знайдену мітку зараховуємо, а відсутність — ні
        bool fullWindow = now - presenceScanStartMs >= t.pollMs;

        // мітку не чути менше заданого часу відсутності — лічильник тримаємо
        uint32_t ref = t.lastSeen ? t.lastSeen : t.since;
        bool absentLongEnough = now - ref >= t.absentMs;

        // 🔥 ЗАПИС РЕЗУЛЬТАТУ (плавне згасання «присутності»)
        float val = 0;
        getValue(t.key, val);
        if (present) setValue(t.key, 3);
        else if (fullWindow && absentLongEnough) setValue(t.key, val > 0 ? val - 1 : 0);

        debugLog(LOG_BLE,
                 "%s = %s",
                 t.addr,
                 present ? "PRESENT" :
                 !fullWindow ? "ABSENT (неповне вікно)" :
                 !absentLongEnough ? "ABSENT (чекаємо час відсутності)" : "ABSENT");
    }

    pPresenceScan->clearResults();

    // перезапускаємо лише якщо скан справді зупинився (напр. дійшов до maxResults)
    if (!pPresenceScan->isScanning())
    {
        pPresenceScan->start(0, false);
        presenceScanStartMs = millis();
    }
}
