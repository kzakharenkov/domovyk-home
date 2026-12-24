// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Вільні виводи плати (J5, J6) — входи, виходи й аналогові входи системного пристрою «Плата контролера»
// (GPIO_101, раніше «Mains monitor»), з 2.3.0. Налаштування — /gpio_map.json, сторінка gpio.html.
// Параметр (вхід, аналоговий) чи керування (вихід) зветься за виводом: gpio6, gpio12…
#ifndef BOARDIO_H
#define BOARDIO_H
#include <Arduino.h>

#define BOARDIO_PINS 8
#define BOARDIO_MAP_FILE "/gpio_map.json"

void boardioSetup();     // до ensureSystemDevices(): читає карту, налаштовує виводи
void boardioLoop();      // у NORMAL_MODE: входи кожні 20 мс, аналогові — раз на секунду; нова карта — тут
void setupBoardioApi();  // GET/POST /api/gpio

// Для completeSystemDevice(): які gpioN має мати пристрій (control — серед керувань)
bool boardioWants(const char* name, bool control);
void boardioForEach(bool control, void (*fn)(const char* name, void* ctx), void* ctx);

// Вихід за ім'ям керування (gpio12): true — це вихід плати, стан записано
bool boardioWrite(const char* name, int value);
bool boardioBootOff(const char* name);   // вихід, що після старту завжди вимкнений

#endif
