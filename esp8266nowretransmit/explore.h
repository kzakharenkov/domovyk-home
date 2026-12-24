// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef EXPLORE_H
#define EXPLORE_H
#include <Arduino.h>
#include "config.h"

// Режим explore (1.0.23, docs/ESPNOW-PROTOCOL.md розд. 4б): вузол, що не спить, запам'ятовує рівень сигналу
// кожного, кого чує в ефірі (за MAC відправника), і за командою контролера надсилає звіт.
// RSSI — з RxControl, який SDK кладе перед кадром 802.11 у буфері прийому (недокументовано, перевірено на
// 1.0.96): data — payload ESP-NOW з 39-го байта кадру; перед кадром 12 байтів RxControl, перший — RSSI,
// додатний: dBm ≈ байт − 100. Розкладку звіряємо за заголовком кадру (0xD0, категорія 127, OUI 18:FE:34).
#ifdef EVENT_FORWARD
#define EXPLORE

// CMD_EXPLORE (MSG_CMD, value): увійти / залишитись у режимі, надіслати звіт, вийти
#define EXPLORE_ON     1
#define EXPLORE_REPORT 2
#define EXPLORE_OFF    0
#define EXPLORE_ONE    0x80     // | номер пакета: переслати лише цей пакет звіту (контролер не почув його)

#define EXPLORE_TIMEOUT  120000   // мс без команди explore — вийти з режиму самому
#define EXPLORE_SOURCES  24       // скільки різних відправників пам'ятаємо
#define EXPLORE_PER_PKT  2        // записів у одному пакеті звіту (fvalue — 12 байтів, запис — 6)
#define EXPLORE_JOINED   0xFF     // seq пакета MSG_EXPLORE: «увійшов у режим», без записів

// Запис звіту: останні 3 байти MAC відправника, середній і найкращий RSSI, кількість пакетів
struct __attribute__((packed)) ExploreEntry
{
    uint8_t mac[3];
    int8_t  avg;
    int8_t  best;
    uint8_t n;
};

extern bool exploreActive;

void exploreRecord(const uint8_t* mac, const uint8_t* data, uint8_t len);   // з onReceive(), до перевірок
void exploreCommand(uint8_t value);   // з onReceive(): лише прапорці, відправка — з loop()
void exploreLoop();
#endif

#endif
