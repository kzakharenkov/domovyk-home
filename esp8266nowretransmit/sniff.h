// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SNIFF_H
#define SNIFF_H
#include <Arduino.h>

// Діагностична збірка реле (-DVER1 -DSNIFF_DIAG) — експерименти перед режимом explore (2026-12-21).
// 1.0.98 (promiscuous разом з ESP-NOW): прослуховування не побачило жодного кадру, реле перезапускалось ~щосекунди.
// 1.0.97: без promiscuous. Пакети вузлів і контролера — широкомовні, тож їх і так приймає onReceive(). RSSI
// беремо з буфера прийому: data вказує на payload ESP-NOW усередині кадру 802.11 (байт 39 кадру), а перед кадром
// SDK кладе 12 байтів RxControl, перший — RSSI. Недокументовано, тож розкладку перевіряємо за заголовком кадру
// (0xD0, категорія 127, OUI 18:FE:34). Результат — у STATE замість температури й порожніх полів:
//   val0 — скільки пакетів пройшли перевірку розкладки (усі прийняті — розкладка та, що треба);
//   val1 — RSSI останнього опитування від контролера (порівняти з /api/link/stats контролера для цього реле);
//   val2 — RSSI останнього STATE вузла SNIFF_NODE (NAN — ще не чули).
// 1.0.96 (дамп 48 байтів перед кадром, 2026-12-21): перед кадром справді RxControl (12 байтів), перед ним — маркер
// EF BE AD DE. Байт 1: біт 4 is_group (1 — широкомовний, 0 — адресний), байти 2–3: довжина кадру (71). Байт 0 —
// RSSI, але додатний: dBm ≈ байт − 100 (контролер → 159: 37…40, контролер чує 159 на −62; далеке реле 166 — 10).
// Пересланий ретранслятором пакет несе nodeId адресата, тож джерело визначати за MAC відправника, не за nodeId.
// У Serial раз на 30 с — таблиця «nodeId: пакетів, останній / найкращий RSSI».
#ifdef SNIFF_DIAG
#ifndef SNIFF_NODE
#define SNIFF_NODE 215          // за чиїм RSSI стежимо у val2 (датчик протікання)
#endif

void sniffLoop();
void sniffOnEspNowRx(const uint8_t* mac, const uint8_t* data, uint8_t len);   // з onReceive()
float sniffLayoutOk();
float sniffCtrlRssi();
float sniffNodeRssi();
#endif

#endif
