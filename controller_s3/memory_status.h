// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

// Пошук, хто з'їдає heap: після кожного кроку циклу (і між циклами — веб, Wi-Fi, BLE) звіряємо
// мінімум вільної пам'яті з моменту старту; нове дно запам'ятовуємо з назвою кроку.
void heapProbe(const char* step);
// Початок проходу циклу: повільний крок міряється від цієї мітки, а не від останнього заміру
// попереднього проходу — інакше незаміряний код (етап старту) приписувався першому кроку (telegramProcess)
void heapProbeMark();
const char* heapMinStep();
uint32_t heapMinValue();
uint32_t heapMinTs();
#define HEAP_STEP(name, call) do { call; heapProbe(name); } while (0)
#include <Arduino.h>

// Стан пам'яті для сторінок додавання пристроїв і застосунків.
// Слоти — місця в кеші значень (MAX_VALUES): кожен параметр пристрою з devices.json
// і кожен застосунок solar_state займає один. Світлофор — за медіаною heap за 30 хв
// (heap_guard) і рестартами через пам'ять за добу; на додавання не впливає.

#define MEM_YELLOW_BLOCK  40000   // медіана largest/free нижче — 🟡
#define MEM_RED_BLOCK     25000  // медіана largest нижче — 🔴 (TG і хмара не працюють)

enum MemoryLevel : uint8_t { MEM_GREEN = 0, MEM_YELLOW = 1, MEM_RED = 2 };

uint16_t cacheSlotsUsed();       // зайняті записи кешу зараз
uint16_t cacheSlotsReserved();   // зарезервовані конфігурацією (не менше зайнятих)
void     memoryStatusInvalidate();  // devices.json / apps.json змінено — перерахувати резерв
MemoryLevel memoryLevel();
void setupMemoryApi();           // GET /api/system/memory
