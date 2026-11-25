// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <ArduinoJson.h>
#include "time_manager.h"
#include "opermodes.h"
#include "measurement.h"
#include "notification.h"
#include "drivers.h"
#include "sd_manager.h"
#include "debug_log.h"

bool timeIsValid = false;
int night_start, night_end;

time_t localMidnightUtc(time_t nowUtc)
{
  struct tm local;
  localtime_r(&nowUtc, &local);

  // встановлюємо 00:00:00 LOCAL
  local.tm_hour = 0;
  local.tm_min = 0;
  local.tm_sec = 0;

  // mktime() повертає UTC timestamp
  return mktime(&local);
}

bool isTimeValid()
{
  time_t now;
  time(&now);

  // 2023-01-01 як мінімальний валідний час
  return (now > 1672531200);
}

int SyncInternetTime()
{
  debugLog(LOG_CORE, "[TIME] Sync NTP");

  configTzTime(
    "EET-2EEST,M3.5.0/3,M10.5.0/4",
    "pool.ntp.org",
    "time.nist.gov");

  struct tm timeinfo;
  int retry = 0;

  while (!getLocalTime(&timeinfo) && retry < SYNC_NTP_RETRY) {
    delay(500);
    Serial.print(".");
    retry++;
  }

  if (retry == SYNC_NTP_RETRY) {
    debugLog(LOG_CORE, "[TIME] Sync failed");
    return -1;
  }

  getLocalTime(&timeinfo);
  debugLog(LOG_CORE, "\n[TIME] OK");

  char ts[64];
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &timeinfo);
  debugLog(LOG_CORE, "Current time: %s", ts);

  return 0;
}

int getCurrentHour()
{
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    return -1;  // час недоступний
  }
  return timeinfo.tm_hour;  // 0..23
}

bool isNightHours()
{
  if (!timeIsValid) return false;

  int h = getCurrentHour();
  if (h < 0) return false;

  // ніч переходить через північ
  if (night_start < night_end) {
    // рідкісний випадок, напр. 1 → 6
    return h >= night_start && h < night_end;
  } else {
    // нормальний випадок: 22 → 7
    return h >= night_start || h < night_end;
  }
}
