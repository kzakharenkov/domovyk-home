// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include "esp_task_wdt.h"

constexpr const char* DEBUG_SETTINGS_FILE =
    "/debug_settings.json";



enum LogTag : uint32_t
{
    LOG_CORE        = 1UL << 0,
    LOG_BLE         = 1UL << 1,
    LOG_AUDIO    = 1UL << 2,
    LOG_CHARGER     = 1UL << 3,
    LOG_SOLAR       = 1UL << 4,
    LOG_THERMOSTAT  = 1UL << 5,
    LOG_BMS         = 1UL << 6,
    LOG_CTRL        = 1UL << 7,
    LOG_ESPNOW      = 1UL << 8,
    LOG_CACHE       = 1UL << 9,
    LOG_DS          = 1UL << 10,
    LOG_KWS         = 1UL << 11,
    LOG_RS485       = 1UL << 12,
    LOG_TG          = 1UL << 13,
    LOG_PROVISION   = 1UL << 14,
    LOG_JSON        = 1UL << 15,
    LOG_PARAM       = 1UL << 16,
    LOG_REKEY       = 1UL << 17,
    LOG_RTC         = 1UL << 18,
    LOG_SCH         = 1UL << 19,
    LOG_GOOGLE      = 1UL << 20
};
struct TagMap
{
    LogTag tag;
    const char* name;
};

    

struct LoggerConfig
{
    uint32_t enabledTags = 0xFFFFFFFF;
    bool serialEnabled = true;
    bool sdEnabled = true;
};

extern LoggerConfig loggerCfg;


void debugLog(LogTag tag, const char* fmt, ...);

// Рядки логу копляться в RTC-буфері (переживає креш і програмний рестарт) і
// пишуться на SD пачкою: раз на DEBUG_LOG_FLUSH_MS, при заповненні на 3/4 або на вимогу
void initDebugLogBuffer();      // першим рядком setup()
void debugLogTick();            // з loop(): скидання буфера на SD
bool debugLogFlush();           // скинути зараз (лише з loop task)
void debugLogRequestFlush();    // попросити скинути при найближчому debugLogTick()

uint32_t rtcCrc32(const void* data, size_t len);   // для структур у RTC-пам'яті
void PrintResetReason(void);
// Найбільший суцільний блок, потрібний для TLS (ESP_SSLClient з буферами 3+1 КБ займає ~10 КБ
// кількома шматками — 25 КБ із запасом). Спільний поріг: хмара, ACK, Telegram, сторож heap.
// Раніше Telegram і сторож брали 32 000 — при блоці 29,7 КБ сповіщення мовчали, а сторож
// перезапускав контролер щогодини-дві (24.11), хоча TLS працював.
#define HEAP_TLS_BLOCK  25000
bool heapOkForHeavyTask();
void heapReportTick();   // стан heap у лог CORE раз на 10 хв

const char* logTagToString(LogTag tag);
bool stringToLogTag(const char* str, LogTag& tag);
bool loadDebugSettings();
bool saveDebugSettings();

inline void enableLogTag(LogTag tag)
{
    loggerCfg.enabledTags |= tag;
}
inline bool isLogEnabled(LogTag tag)
{
    return (loggerCfg.enabledTags & tag);
}
inline void disableLogTag(LogTag tag)
{
    loggerCfg.enabledTags &= ~((uint32_t)tag);
}

extern const TagMap tagMap[];
extern const size_t TAG_COUNT;
