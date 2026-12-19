// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef APPDETECTOR
#define APPDETECTOR
#include "measurement.h"
#include <Arduino.h>

// Детектор подій: подія — це прихід нового пакета від датчика (setValue()
// оновлює lastSuccessTs вхідного параметра), значення не важливе. Після
// події застосунок holdTime активний; повторні пакети у вікні його продовжують.
struct DetectorState {
    uint32_t key = 0;
    uint32_t alertKey = 0;
    uint32_t holdTime = 60000;  // мс
    bool enabled = false;
    bool groupEnabled = true;
    bool active = false;
};

extern bool detectorStateDirty;

void processDetectorLogic();
bool handleDetectorStates(JsonObject app, Print& out, bool& firstField);

#endif
