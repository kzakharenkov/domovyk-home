// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef BLETAGS
#define BLETAGS
#include "measurement.h"
#include <Arduino.h>
void processBlePresence();
void readBlePresence();
void blePresenceRestart();   // сканер спільний із провізією — перезапустити зі своїми параметрами
static bool bleDevicePresent(const String& addrStr);
static void initBlePresenceScanner();
#endif
