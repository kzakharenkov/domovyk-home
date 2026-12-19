// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LINKSTAT_H
#define LINKSTAT_H

#include <Arduino.h>

// Якість зв'язку з бездротовими пристроями (ESP-NOW, BLE) для карток на сторінці
// пристроїв. Лише в ОЗП (~32 Б на пристрій), без запису у флеш: дані діагностичні,
// після рестарту накопичуються заново. Ключ — MAC / BLE-адреса пристрою.

#define LINK_MAX      40   // скільки пристроїв відстежуємо
#define LINK_RSSI_N    8   // останні значення RSSI (мін / середнє)
#define LINK_HIST_N   16   // останні опитування ESP-NOW (пропущені)

// Прийнято пакет / рекламу від mac з рівнем rssi (дБм)
void linkRssi(const uint8_t* mac, int rssi);

// ESP-NOW: вузлу надіслано опитування. Якщо попереднє лишилось без відповіді — пропуск
void linkPollSent(const uint8_t* mac);

// ESP-NOW: вузол прислав STATE (відповідь на опитування або власну подію)
void linkAnswered(const uint8_t* mac);

// ESP-NOW: вузол підтвердив команду (ACK) — живий, але це не відповідь на опитування
void linkAlive(const uint8_t* mac);

// {"links":[{"addr","rssi","min","avg","seen","answered","polls","miss"}]}
// seen / answered — секунд тому (null — ще не було)
void writeLinkStatsJson(Print& out);

#endif
