// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef VSCONTROL
#define VSCONTROL
#include "measurement.h"
#include <Arduino.h>

// «Контроль значення» з 1.1.110 — тривога за умовами: до 4 умов «вхід — знак — поріг»,
// усі (І) або будь-яка (АБО). Старий формат (одне значення між llimit і hlimit) читається
// як «будь-яка»: значення > hlimit або значення < llimit.
#define VC_MAX_CONDS 4

enum VcOp : uint8_t { VC_LT, VC_LE, VC_GT, VC_GE, VC_EQ, VC_NE };

struct VcCond {
    uint32_t key = 0;
    float v = 0;
    uint8_t op = VC_GT;
    bool ctrl = false;     // вхід — стан виходу (кеш керувань, 0/1), а не виміряне значення
    bool time = false;     // «час доби» (з 2.1.0): виконується з from до to (хвилини доби; from > to — через північ)
    uint16_t from = 0;
    uint16_t to = 0;
    float h = 0;           // гістерезис (з 2.0.1): умова, що виконалась, тримається, доки значення
                           // не відійде за поріг на h (для «<»: норма від v + h, для «>»: від v − h)
};

struct ValueState {
    uint32_t alertKey = 0;
    bool enabled = false;
    uint32_t appHash = 0;
    uint32_t outKey = 0;   // необов'язковий вихід (controls.output): повторює тривогу
    bool invert = false;   // preset.invert: у тривозі — 0, у нормі — 1
    bool any = false;      // mode "any" — досить однієї умови
    bool noData = false;   // preset.noData: окреме сповіщення, якщо даних немає 5 хв
    bool night = true;     // alert.night — для сповіщення «немає даних»
    uint8_t n = 0;
    VcCond c[VC_MAX_CONDS];
    bool ct[VC_MAX_CONDS] = { false };   // умова виконувалась на попередній оцінці — для гістерезису
    uint16_t dOn = 0;      // затримка тривоги, с
    uint16_t dOff = 0;     // затримка норми, с
    int8_t alarm = -1;     // стан після затримок: -1 — ще не оцінено після старту
    uint32_t pendSince = 0;   // millis() початку очікування зміни стану, 0 — не чекаємо
    uint32_t lostSince = 0;   // millis() відколи немає даних, 0 — дані є
    bool lostSent = false;
    char name[40] = "";
};

extern bool ValueStateDirty;

void loadValueStateKeys();
void processValueStateLogic();
bool handleValueStates(JsonObject app, Print& out, bool& firstField);
void ensureValueStatesLoaded();

#endif
