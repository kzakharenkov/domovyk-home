// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>
#include "debug_log.h"   // HEAP_TLS_BLOCK

// Захист від фрагментації heap: якщо найбільший суцільний блок тримається нижче
// HEAP_CRITICAL_BLOCK довше HEAP_CRITICAL_TIME і не відновлюється — рестарт у
// безпечний момент. Перший за HEAP_RESTART_WINDOW рестарт «тихий» (без
// повідомлення в Telegram), повторний — з повідомленням: це вже схоже на витік.
// Позначка рестарту живе в RTC-пам'яті (переживає програмний рестарт).

#define HEAP_GUARD_INTERVAL   10000          // мс між перевірками
#define HEAP_CRITICAL_BLOCK   HEAP_SSL_BLOCK // той самий поріг, що heapOkForSsl(): нижче — хмара й Telegram не працюють
#define HEAP_CRITICAL_TIME    (20UL * 60000) // мс безперервно нижче порогу
#define HEAP_LOW_LOG_DELAY    60000          // короткі провали (TLS) у лог не пишемо
#define HEAP_DEAD_BLOCK       4096           // аварійний рівень: нижче не живе вже ніщо (мережа, TG, хмара) —
#define HEAP_DEAD_TIME        120000UL       //   рестарт через 2 хв, а не 20 (05.12: largest=140, мережа мертва;
                                             //   06.12: largest ~2,3 КБ — мережа лежала 19 хв, поріг 2 КБ не спрацював)
#define HEAP_RESTART_WINDOW   (6UL * 3600)   // с: вікно, в якому повторний рестарт не тихий
#define HEAP_RESTART_HIST     4              // скільки останніх рестартів пам'ятати (для світлофора)
#define HEAP_SAMPLE_INTERVAL  60000          // мс між зразками для медіани
#define HEAP_SAMPLE_COUNT     30             // зразків у вікні медіани (30 хв)

void heapGuardInit();              // у setup() до initNotifications()
void heapGuardTick();              // у NORMAL_MODE
bool heapGuardSilentBoot();        // цей запуск — тихий рестарт
uint8_t heapGuardRepeatCount();    // >1: рестарт через пам'ять, N-й за вікно
uint8_t heapGuardRestarts24h();    // рестартів через пам'ять за останню добу
void heapGuardMedian(uint32_t& freeHeap, uint32_t& largest);  // медіана за HEAP_SAMPLE_COUNT хв
