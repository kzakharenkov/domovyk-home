// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef APPTHERMOSTAT
#define APPTHERMOSTAT
#include "measurement.h"
#include <Arduino.h>
#define LOCAL_THERMOSTAT_ENABLED  (1 << 0)
#define LOCAL_THERMOSTAT_STATE    (1 << 1)  // запит на тепло
#define VALVE_OPENED              (1 << 2)
#define VALVE_SYNCED              (1 << 3)  // стан клапана після старту вже надіслано
#define WEATHER_ENABLED           (1 << 4)  // до заданої додається морозна надбавка за вуличною t

// Після старту чекаємо температур усіх кімнат не довше — потім котел узгоджуємо як є
#define THERMO_SYNC_WAIT_MS       180000UL

// Провітрювання: кімната на цей час виключена з роботи — не просить тепла, клапан закритий
#define THERMO_AIRING_MS          (15UL * 60UL * 1000UL)

// «Мені холодно»: кімната просить тепла (клапан і котел), не змінюючи налаштувань, доки не
// нагріється на WARM_DELTA від моменту натискання (не вище WARM_MAX), але не довше WARM_MS;
// датчик не оновлювався WARM_STALE_MS — стоп. Провітрювання й підігрів скасовують одне одного
#define THERMO_WARM_MS            (60UL * 60UL * 1000UL)
#define THERMO_WARM_DELTA         1.0f
#define THERMO_WARM_MAX           24.0f
#define THERMO_WARM_STALE_MS      (10UL * 60UL * 1000UL)

// Погодна компенсація (app["weather"]): чим холодніше надворі, тим вища уставка —
// у мороз сухіше повітря й холодніші стіни.
//   уставка_день = min(base + k·clamp(REF − Tвул_згл, 0, SPAN), max)
//   уставка_ніч  = max(уставка_день − night, nmin);  межі = уставка ∓ hyst
#define WEATHER_REF_OUT     10.0f     // °C: вище — надбавки немає
#define WEATHER_SPAN        30.0f     // °C: нижче REF − SPAN надбавка не росте
#define WEATHER_TAU_S       43200.0f  // стала згладжування вуличної t (12 год)
#define WEATHER_STEP        0.2f      // уставку міняємо лише кроком ≥ 0,2 °C
#define WEATHER_STALE_MS    3600000UL // без вуличних даних годину — задана без надбавки
#define THERMO_NO_HEAT_SET  5.0f      // задана ≤ — «не гріти»: морозна надбавка не додається

// Головки нормально закриті (NC): «відкрито» = реле ввімкнене, на головці напруга.
// До 2026-10 стояли нормально відкриті — тоді було навпаки (OPEN_VALVE 0).
// setControlValue() тут оперує «логічним» станом ControlEntry (1 = реле ВКЛ),
// а data.cpp інвертує його для ESP-NOW-дроту. Див. BUG-9 у docs/KNOWN-BUGS.md.
#define OPEN_VALVE 1
#define CLOSE_VALVE 0

struct thermoState {
    uint32_t appHash = 0;
    uint32_t tkey = 0;
    uint32_t valveKey= 0;
    uint8_t status = 0;

    // Задана температура (з 2.0.1 — і без компенсації; чотирьох меж у налаштуваннях більше немає):
    // межі = задана ∓ wHyst; погодна компенсація додає морозну надбавку
    float wBase = 20.0f;      // задана температура вдень
    float wNightBase = 18.5f; // задана температура вночі (≤ THERMO_NO_HEAT_SET — «не гріти»)

    // Погодна компенсація
    uint32_t outKey = 0;      // датчик вуличної температури
    float wK = 0.045f;        // °C надбавки на 1 °C морозу нижче REF
    float wMax = 22.5f;       // максимальна задана температура (і вдень, і вночі)
    float wHyst = 0.3f;       // межі = задана температура ∓ hyst
    float wAdd = NAN;         // застосована морозна надбавка (з кроком WEATHER_STEP)

    uint32_t airingUntil = 0; // millis() кінця провітрювання, 0 — ні; лише в RAM
    uint32_t alertKey = 0;    // сповіщення про кінець провітрювання (блок alert), 0 — немає
    uint32_t warmUntil = 0;   // millis() кінця «Мені холодно», 0 — ні; лише в RAM
    float warmTo = NAN;       // гріти до цієї температури
};

extern bool thermoStateDirty;

void loadthermoStateKeys();
void processthermoStateLogic();
void ensurethermoStatesLoaded();
void setBoilerControl(uint32_t boilerKey, bool state);
void setValveControl(uint32_t valveKey, bool state);
struct thermoState * findthermoState(const char* id);
void thermoLimits(const thermoState& st, bool night, float& lowLimit, float& highLimit);
bool thermoWeatherActive(const thermoState& st);
bool thermoOutdoor(uint32_t outKey, float& t);   // згладжена вулична t

bool handlethermoStates(JsonObject app, Print& out, bool& firstField);

// Запит з веб-обробника (задача async_tcp): виконує loop() у processthermoStateLogic()
void requestThermoAiring(const char* appId, bool on);
uint32_t thermoAiringLeftSec(const thermoState& st);
void requestThermoWarm(const char* appId, bool on);
uint32_t thermoWarmLeftSec(const thermoState& st);

// Задана з розкладу (подія «Термостат: задана температура»): планувальник щохвилини передає всі діючі
// зараз — таблиця в RAM замінюється цілком; кімната без події — знову день / ніч
#define THERMO_SCHED_SLOTS 8
struct ThermoSched {
    uint32_t appHash;
    float set;          // задана на час події, °C
    int16_t endMin;     // кінець, хвилина доби (для «до 18:00»)
};
void thermoScheduleSet(const ThermoSched* list, uint8_t count);
bool thermoScheduleFor(uint32_t appHash, ThermoSched& out);


#endif
