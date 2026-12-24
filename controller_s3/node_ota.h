// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NODE_OTA
#define NODE_OTA
#include <Arduino.h>
#include "espnow_manager.h"

// OTA ESP-NOW-вузлів (ESP8266). Контролер кладе .bin у флеш (/fw/node_<id>.bin),
// шле вузлу EspNowOtaPacket з Wi-Fi та одноразовим токеном; вузол тимчасово
// заходить у Wi-Fi і забирає файл з GET /api/node/fw. Одночасно — одне
// OTA-завдання та один запит CMD_INFO; підсумок пишеться в devices.json → fw.

// Варіанти прошивки вузла (MSG_INFO.value) і маркер в образі "CLDLS-NODE:<name>;"
#define NODE_VARIANT_THERMOSTAT 1
#define NODE_VARIANT_DOOR       3
#define NODE_VARIANT_SOLAR      4    // вуличний датчик ESP-01: AHT10 + INA226
#define NODE_VARIANT_LEAK       5    // плата датчика подій з XKC-Y26 на J3 (протікання)
#define NODE_VARIANT_KEYS       6    // ключниця: плата датчика подій рев. G, гачки на J4
#define NODE_VARIANT_CATSENSOR  10

#define NODE_OTA_CONFIRM_TIMEOUT 300000  // після завантаження чекаємо MSG_INFO, мс

void setupNodeOtaApi();
void nodeOtaLoop();
bool nodeOtaBusy();                            // триває OTA-завдання вузла
void nodeOtaOnRx(uint8_t nodeId);              // з callback прийому ESP-NOW
void nodeOtaOnInfo(const EspNowPacketV3& pkt); // з loop(), пакет уже розшифровано

#endif
