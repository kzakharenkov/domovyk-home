// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Wire.h>
#include <RTClib.h>
#include <sys/time.h>
#include "debug_log.h"
#include "rtc.h"

static RTC_DS3231 rtc_clock;
static bool rtc_initialized = false;

static unsigned long lastCheckMillis = 0;
static const unsigned long CHECK_INTERVAL = 3600000;  // перевірка раз на годину
static const long DRIFT_THRESHOLD = 5;                // 5 секунд допустимого розходження

bool rtcInit(uint8_t sda, uint8_t scl)
{
    Wire.begin(sda, scl);

    if (!rtc_clock.begin()) {
        debugLog(LOG_RTC, "[RTC] DS3231 not found");
        rtc_initialized = false;
        return false;
    }

    rtc_initialized = true;
    debugLog(LOG_RTC, "[RTC] DS3231 is OK");
    return true;
}

bool rtcHasValidTime()
{
    if (!rtc_initialized) return false;

    if (rtc_clock.lostPower()) {
        debugLog(LOG_RTC, "[RTC] Lost power");
        return false;
    }

    DateTime now = rtc_clock.now();

    // перевірка що час адекватний (після 2023 року)
    if (now.unixtime() < 1700000000) {
        debugLog(LOG_RTC, "[RTC] Invalid timestamp in chip");
        return false;
    }

    return true;
}

void rtcPeriodicSync()
{
    if (!rtc_initialized) return;

    if (millis() - lastCheckMillis < CHECK_INTERVAL) return;

    lastCheckMillis = millis();

    if (!rtcHasValidTime()) return;

    DateTime rtcNow = rtc_clock.now();

    time_t sysNow;
    time(&sysNow);

    long diff = abs((long)sysNow - (long)rtcNow.unixtime());

    if (diff > DRIFT_THRESHOLD) {
        debugLog(LOG_RTC, "[RTC] Drift detected: %ld sec → correcting\n", diff);
        rtc_clock.adjust(DateTime(sysNow));
    }
}

bool rtcLoadToSystem()
{
    if (!rtcHasValidTime()) return false;

    DateTime now = rtc_clock.now();

    struct timeval tv;
    tv.tv_sec = now.unixtime();
    tv.tv_usec = 0;

    settimeofday(&tv, NULL);

    debugLog(LOG_RTC, "[RTC] Loaded to system: %s", now.timestamp().c_str());
    return true;
}

bool rtcSaveFromSystem()
{
    if (!rtc_initialized) return false;

    time_t now;
    time(&now);

    if (now < 1700000000) {
        debugLog(LOG_RTC, "[RTC] System time invalid, not saving");
        return false;
    }

    rtc_clock.adjust(DateTime(now));

    debugLog(LOG_RTC, "[RTC] Updated from system time");
    return true;
}
