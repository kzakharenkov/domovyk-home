// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef TIME_MAN
#define TIME_MAN
#include <Arduino.h>

#define SECONDS_PER_HOUR 3600.0f
#define SYNC_NTP_WAIT_MS 10000   // скільки на старті чекати NTP, далі — годинник DS3231

extern int night_start, night_end;

int SyncInternetTime();
int getCurrentHour();
bool isNightHours();
bool isTimeValid();
time_t localMidnightUtc(time_t nowUtc);
#endif
