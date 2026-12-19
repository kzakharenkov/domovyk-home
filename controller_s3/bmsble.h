// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef BMSBLE
#define BMSBLE
#include <Arduino.h>
#include <NimBLEDevice.h>

// ===== STATE =====
enum BmsState {
    BMS_IDLE,
    BMS_CONNECT,
    BMS_WAIT_READY,
    BMS_REQ1,
    BMS_WAIT_ACK,
    BMS_REQ2,
    BMS_WAIT_DATA,
    BMS_DISCONNECT,
    BMS_DISCONNECT_WAIT
};

void initBmsBle();
void processAllBms();
void scanBleDevices();
std::string extractCompleteName(const NimBLEAdvertisedDevice* dev);
BmsState GetBMSstate();

#endif
