// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef PROVISION
#define PROVISION
#include <Arduino.h>

struct DeviceConfig {
    uint8_t nodeId;
    uint8_t lmk[16];
    uint8_t valid;   // 0xA5 = валідно
};

void loadConfig();
void saveConfig();
uint32_t genRandom32();
void generateKey(uint8_t* key);
void provisionMode();

extern DeviceConfig cfg;
extern bool provisioningStarted;
extern bool noconfig;

// Ключ провізії, ще не підтверджений контролером (див. provision.cpp)
extern uint8_t pendingLmk[16];
extern bool pendingKey;
extern volatile bool pendingKeyConfirmed;
const uint8_t* helloKey();
#endif
