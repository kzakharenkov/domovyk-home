// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SOLAR_SENSORS
#define SOLAR_SENSORS
#include <Arduino.h>

// Вуличний датчик (варіант SOLAR): AHT10 — температура й вологість, INA226 — струм
// малої еталонної панелі («датчик сонця»). Обидва на I2C GPIO0/GPIO2 ESP-01

extern float humidity;     // %, AHT10
extern float solarCurrent; // мА, INA226
extern float solarVoltage; // В, INA226 (поки не передається — немає вільного поля)
extern bool  solarStarted; // I2C запущено (після вікна провізії)

// Біти STATE.value: що з датчиками (у журналі контролера — st=…)
#define SOLAR_ST_AHT_READ  0x01   // останнє читання AHT10 вдалося
#define SOLAR_ST_INA_READ  0x02   // останнє читання INA226 вдалося
#define SOLAR_ST_I2C       0x04   // I2C запущено (вікно провізії минуло, GPIO0 був HIGH)
#define SOLAR_ST_AHT_BEGIN 0x08   // aht.begin() повернув true
#define SOLAR_ST_INA_BEGIN 0x10   // ina.begin() повернув true
#define SOLAR_ST_SWAPPED   0x20   // SDA/SCL під'єднано навпаки, вузол працює так
#define SOLAR_ST_BUS_DEV   0x40   // на шині відповів хоч один пристрій

void solarBegin();
void solarLoop();
uint8_t solarStatus();
#endif
