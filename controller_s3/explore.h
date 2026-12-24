// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

// Explore (2.1.7): хто кого чує в мережі ESP-NOW — для вибору ретрансляторів (docs/ESPNOW-PROTOCOL.md, розд. 4б).
// Контролер просить реле (вузли 1.0.23+, що не сплять) запам'ятовувати рівень сигналу всіх, кого вони чують,
// сам опитує кожне реле 5 разів, далі майстер на provisioning.html просить розбудити сплячі датчики; наприкінці
// реле надсилають звіти. Рекомендації рахує сторінка: тут лише таблиця «хто кого чує».
// Звичайна робота (опитування, команди, події) під час explore не зупиняється.

#define CMD_EXPLORE    5
#define MSG_EXPLORE    10
#define EXPLORE_ON     1
#define EXPLORE_REPORT 2
#define EXPLORE_OFF    0
#define EXPLORE_ONE    0x80   // | номер пакета: перепитати один пакет звіту (вузли 1.0.24)
#define EXPLORE_JOINED 0xFF   // seq MSG_EXPLORE: реле увійшло в режим

struct EspNowPacketV3;

void exploreRx(const uint8_t* mac, int rssi, const uint8_t* data);   // з callback ESP-NOW, до відсіву дублікатів
void exploreOnPacket(const EspNowPacketV3& pkt);                     // розшифрований MSG_EXPLORE (loop)
void exploreLoop();
void setupExploreApi();
