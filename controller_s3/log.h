// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LOG
#define LOG
#include "measurement.h"
#include <Arduino.h>

#define LOG_RETENTION_DAYS 2   // S3: добовий архів ~440 КБ, бюджет логів у флеші ~2 МБ (ESP32 + SD — 5)
#define LOG_INTERVAL_SEC   (5UL * 60UL)  // 5 хв

#define APPLICATIONS_LOG   "/logs/log.csv"

void restoreLogState();
void cleanupOldLogs();
uint32_t fileDateToDayStamp(const char* name);
uint32_t previousDay(uint32_t dayStamp);
void loggerTick();

#endif
