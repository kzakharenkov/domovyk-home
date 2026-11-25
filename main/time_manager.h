// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef TIME_MAN
#define TIME_MAN
#include <Arduino.h>

#define SECONDS_PER_HOUR 3600.0f
#define SYNC_NTP_RETRY   50

extern int night_start, night_end;

int SyncInternetTime();
int getCurrentHour();
bool isNightHours();
bool isTimeValid();
time_t localMidnightUtc(time_t nowUtc);
#endif
