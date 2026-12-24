// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "esp_heap_caps.h"
#include "core.h"
#include "web.h"
#include "memory_status.h"

extern AsyncWebServer server;

static uint32_t probeMin  = UINT32_MAX;
static char     probeStep[40] = "";   // кирилиця — 2 байти на літеру
static uint32_t probeTs   = 0;

// Повільний крок циклу (мережа без інтернету, файли) — у журнал: цикл стоїть, сторінки й світлодіод теж
#define SLOW_STEP_MS      3000
#define SLOW_STEP_LOG_MS  10000   // не частіше одного запису за 10 с
static uint32_t stepStartMs = 0;
static uint32_t slowLogMs   = 0;

void heapProbe(const char* step)
{
    loopWatchStep(step);   // сторож циклу: після рестарту видно, де застряг
    uint32_t nowMs = millis();
    if (stepStartMs && nowMs - stepStartMs > SLOW_STEP_MS && nowMs - slowLogMs > SLOW_STEP_LOG_MS) {
        slowLogMs = nowMs;
        debugLog(LOG_CORE, "[LOOP] повільний крок «%s»: %lu мс", step, (unsigned long)(nowMs - stepStartMs));
    }
    stepStartMs = millis();
    uint32_t m = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
    if (m >= probeMin) return;
    probeMin = m;
    strlcpy(probeStep, step, sizeof(probeStep));
    probeTs = time(nullptr);
    if (m < 20000)
        debugLog(LOG_CORE, "[HEAP] нове дно %lu Б — крок «%s»", (unsigned long)m, step);
}
void heapProbeMark() { stepStartMs = millis(); }

const char* heapMinStep() { return probeStep; }
uint32_t heapMinValue()   { return probeMin == UINT32_MAX ? 0 : probeMin; }
uint32_t heapMinTs()      { return probeTs; }

#define MEM_RESERVED_TTL  60000   // мс: резерв перераховується не частіше (читання файлів)

static volatile bool     reservedValid = false;
static volatile uint16_t reservedSlots = 0;
static uint32_t          reservedTs    = 0;

uint16_t cacheSlotsUsed()
{
    uint16_t n = 0;
    for (int i = 0; i < MAX_VALUES; i++)
        if (cache[i].key != 0) n++;
    return n;
}

void memoryStatusInvalidate()
{
    reservedValid = false;
}

// Сума параметрів усіх пристроїв + застосунки solar_state (пишуть у кеш під appHash)
static uint16_t countReservedSlots()
{
    uint16_t n = 0;

    StaticJsonDocument<64> devFilter;
    devFilter["params"] = true;

    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson) {

            StaticJsonDocument<768> dev;
            if (deserializeJson(dev, objJson,
                    DeserializationOption::Filter(devFilter))) return;

            JsonObject params = dev["params"];
            if (!params.isNull()) n += params.size();
        });

    StaticJsonDocument<64> appFilter;
    appFilter["typeId"] = true;

    parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<128> app;
            if (deserializeJson(app, objJson,
                    DeserializationOption::Filter(appFilter))) return;

            if (strcmp(app["typeId"] | "", "solar_state") == 0) n++;
        });

    return n;
}

uint16_t cacheSlotsReserved()
{
    if (!reservedValid || millis() - reservedTs >= MEM_RESERVED_TTL)
    {
        reservedSlots = countReservedSlots();
        reservedTs    = millis();
        reservedValid = true;
    }

    uint16_t used = cacheSlotsUsed();
    return reservedSlots > used ? reservedSlots : used;
}

MemoryLevel memoryLevel()
{
    uint32_t medFree, medLargest;
    heapGuardMedian(medFree, medLargest);
    uint8_t restarts = heapGuardRestarts24h();

    if (medLargest < MEM_RED_BLOCK || restarts >= 2) return MEM_RED;
    if (medLargest < MEM_YELLOW_BLOCK || medFree < MEM_YELLOW_BLOCK || restarts == 1)
        return MEM_YELLOW;
    return MEM_GREEN;
}

void setupMemoryApi()
{
    // Без токена: лише цифри, потрібні сторінкам ще до входу
    server.on("/api/system/memory", HTTP_GET, [](AsyncWebServerRequest* request) {

        uint32_t medFree, medLargest;
        heapGuardMedian(medFree, medLargest);

        AsyncResponseStream* res = request->beginResponseStream("application/json");
        bool first = true;

        res->print("{");
        jsonUInt(*res, first, "cacheUsed",       cacheSlotsUsed());
        jsonUInt(*res, first, "cacheReserved",   cacheSlotsReserved());
        jsonUInt(*res, first, "cacheMax",        MAX_VALUES);
        jsonUInt(*res, first, "free",            ESP.getFreeHeap());
        jsonUInt(*res, first, "largest",         heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        jsonUInt(*res, first, "minFree",         ESP.getMinFreeHeap());
        jsonUInt(*res, first, "medianFree",      medFree);
        jsonUInt(*res, first, "medianLargest",   medLargest);
        jsonUInt(*res, first, "heapRestarts24h", heapGuardRestarts24h());
        jsonUInt(*res, first, "level",           memoryLevel());
        jsonUInt(*res, first, "minAtTs",         heapMinTs());
        res->printf(",\"minAt\":\"%s\"", heapMinStep());
        webStaticJson(*res, first);   // черга файлів сайту
        res->print("}");

        request->send(res);
    });
}
