// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DEVICECONTROL
#define DEVICECONTROL
#include "measurement.h"
#include "server_applications.h"
#include <Arduino.h>
bool handleDeviceControl(JsonObject app, Print& out, bool& first);
#endif
