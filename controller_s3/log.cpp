// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "log.h"
#include "time_manager.h"
#include "sd_manager.h"
#include "measurement.h"
#include "data.h"
#include "debug_log.h"

time_t lastLogTs = 0;
static time_t currentLogDayStart = 0;
static uint32_t lastCleanupDay = 0;

uint32_t dayStampFromTime(time_t ts)
{
  struct tm t;
  localtime_r(&ts, &t);

  return (t.tm_year % 100) * 10000 +
         (t.tm_mon + 1) * 100 +
         t.tm_mday;
}

uint32_t previousDay(uint32_t dayStamp)
{
  struct tm t = {};

  t.tm_year = 2000 + (dayStamp / 10000) - 1900;
  t.tm_mon  = ((dayStamp / 100) % 100) - 1;
  t.tm_mday = dayStamp % 100;

  time_t ts = mktime(&t);
  ts -= 86400;

  localtime_r(&ts, &t);

  return (t.tm_year % 100) * 10000 +
         (t.tm_mon + 1) * 100 +
         t.tm_mday;
}

uint32_t fileDateToDayStamp(const char* name)
{
  struct tm t = {};

  t.tm_mday = (name[0] - '0') * 10 + (name[1] - '0');
  t.tm_mon  = (name[2] - '0') * 10 + (name[3] - '0') - 1;
  t.tm_year = 2000 + (name[4] - '0') * 10 + (name[5] - '0') - 1900;

  time_t ts = mktime(&t);
  if (!ts) return 0;

  return dayStampFromTime(ts);
}

void cleanupOldLogs()
{
  time_t now = time(nullptr);
  if (now < 1700000000) return;

  uint32_t today = dayStampFromTime(now);
  if (lastCleanupDay == today) return;
  lastCleanupDay = today;

  uint32_t minDay = today;
  for (int i = 0; i < LOG_RETENTION_DAYS; i++)
    minDay = previousDay(minDay);

  File root = LittleFS.open(SD_DIR_LOGS);
  if (!root) return;

  File file;
  while ((file = root.openNextFile())) {

    char name[16];
    const char* raw   = file.name();
    const char* slash = raw ? strrchr(raw, '/') : nullptr;
    strlcpy(name, slash ? slash + 1 : (raw ? raw : ""), sizeof(name));
    file.close();

    // архів доби: DDMMYYa.csv
    if (strlen(name) != 11) continue;
    if (strcmp(name + 6, "a.csv") != 0) continue;

    bool digits = true;
    for (int i = 0; i < 6; i++)
      if (!isdigit((unsigned char)name[i])) digits = false;
    if (!digits) continue;

    uint32_t fileDay = fileDateToDayStamp(name);
    if (!fileDay) continue;

    if (fileDay < minDay) {
      char path[24];
      snprintf(path, sizeof(path), SD_DIR_LOGS "/%s", name);
      debugLog(LOG_CORE, "[FS] Removing old log: %s", path);
      LittleFS.remove(path);
    }
  }

  root.close();

  // старі архіви налагоджувального журналу (раз на добу і першого разу після старту)
  SdLock sdGuard;
  if (sdGuard) pruneDebugLogs();
}

void loggerTick()
{
    time_t now = time(nullptr);
    if (now < 1700000000) return;

    // історію читає веб-обробник з іншої задачі — ротацію й запис тримаємо під замком
    SdLock sdGuard;
    if (!sdGuard) return;

    // ===== ROTATION =====
    time_t todayStart = localMidnightUtc(now);

    if (currentLogDayStart != 0 && todayStart != currentLogDayStart) {

        struct tm tm;
        localtime_r(&currentLogDayStart, &tm);

        char archiveName[24];
        snprintf(archiveName, sizeof(archiveName),
                 SD_DIR_LOGS "/%02d%02d%02da.csv",
                 tm.tm_mday,
                 tm.tm_mon + 1,
                 tm.tm_year % 100);

        LittleFS.remove(archiveName);
        LittleFS.rename(APPLICATIONS_LOG, archiveName);

        lastLogTs = 0;
    }

    currentLogDayStart = todayStart;

    // ===== НІ ЗМІН → НЕ ПИШЕМО =====
    if (!hasChanges()) return;

    // ===== MIN INTERVAL =====
    if (lastLogTs && (now - lastLogTs < LOG_INTERVAL_SEC)) return;

    File f = LittleFS.open(APPLICATIONS_LOG, FILE_APPEND);
    if (!f) return;

    // ===== ПИШЕМО ВЕСЬ КЕШ =====
    for (int i = 0; i < MAX_VALUES; i++) {

        ValueEntry& e = cache[i];

        if (e.key == 0) continue;

        f.printf("%lu,%u,%.3f,%u,%u\n",
            (unsigned long)now,
            e.key,
            e.value,
            e.valid ? 1 : 0,
            e.online ? 1 : 0
        );
    }

    f.close();

    lastLogTs = now;

    // 🔥 ОСЬ ТУТ СКИДАЄМО
    clearChanges();
}


void restoreLogState()
{
  File f = LittleFS.open(APPLICATIONS_LOG, FILE_READ);
  if (!f) return;

  String line;
  time_t lastTs = 0;

  while (f.available()) {
    line = f.readStringUntil('\n');
    if (line.length() > 10 && isdigit(line[0])) {
      lastTs = atol(line.c_str());
    }
  }
  f.close();

  if (!lastTs) return;

  lastLogTs = lastTs;
  currentLogDayStart = localMidnightUtc(lastTs);
debugLog(LOG_CORE,"[FS] Restored log: last=%lu dayStart=%lu\n",
                (unsigned long)lastLogTs,
                (unsigned long)currentLogDayStart);
}
