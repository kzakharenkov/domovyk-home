// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ArduinoJson.h>
#include "time_manager.h"
#include "opermodes.h"
#include "measurement.h"
#include "notification.h"
#include "drivers.h"
#include "sd_manager.h"
#include "debug_log.h"
#include "data.h"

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
    tzPosix,                  // налаштування id 7 (майстер першого входу)
    "pool.ntp.org",
    "time.nist.gov");

  struct tm timeinfo;

  // getLocalTime() типово сам чекає до 5 с — з 50 повторами старт без інтернету стояв ~4,5 хв (веб-сервер
  // не запущено, світлодіод не блимає; тест А2 18.12: роутер без WAN приймає з'єднання на 8.8.8.8:53, тож
  // isInternetAvailable() каже «так»). Тепер — разом не довше SYNC_NTP_WAIT_MS, далі годинник DS3231;
  // SNTP працює далі сам і виправить час, щойно інтернет з'явиться
  unsigned long t0 = millis();
  while (!getLocalTime(&timeinfo, 0) && millis() - t0 < SYNC_NTP_WAIT_MS) {
    delay(250);
  }

  if (!getLocalTime(&timeinfo, 0)) {
    debugLog(LOG_CORE, "[TIME] Sync failed");
    return -1;
  }

  debugLog(LOG_CORE, "[TIME] OK за %lu мс", (unsigned long)(millis() - t0));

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
