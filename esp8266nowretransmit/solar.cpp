// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "config.h"

#ifdef SOLAR

#include <Arduino.h>
#include <Wire.h>
#include <INA226.h>
#include <Adafruit_AHT10.h>
#include "solar.h"
#include "esp_now_manager.h"
#include "provision.h"

// Температура — та сама змінна, що й у DS18B20 інших варіантів: її шле sendState()
float temperature = 0;
float humidity = 0;
float solarCurrent = 0;
float solarVoltage = 0;
bool  solarStarted = false;

static INA226 ina(INA_ADDR);
static Adafruit_AHT10 aht;

// Результат begin() — лише для діагностики. Читаємо датчики завжди, як і стара
// прошивка: Adafruit AHT10 повертає false з begin(), коли в статусі клона немає біта
// калібрування, хоча датчик читається нормально (через це вузол слав нулі)
static bool ahtBeginOk = false;
static bool inaBeginOk = false;
static bool ahtReadOk = false;
static bool inaReadOk = false;
static uint8_t ahtFails = 0;
static uint8_t inaFails = 0;

static bool pinsSwapped = false;   // SDA/SCL під'єднано навпаки — працюємо так
static bool busDevice = false;     // хоч один пристрій відповів на шині

// Завислий датчик тримає SDA в нулі (AHT10 цим відомий): до 9 тактів SCL, поки
// він не дочитає свій байт і не відпустить лінію, далі STOP
static void i2cRecover(uint8_t sda, uint8_t scl)
{
    pinMode(sda, INPUT_PULLUP);
    pinMode(scl, OUTPUT_OPEN_DRAIN);
    digitalWrite(scl, HIGH);

    for (uint8_t i = 0; i < 9 && digitalRead(sda) == LOW; i++)
    {
        digitalWrite(scl, LOW);
        delayMicroseconds(5);
        digitalWrite(scl, HIGH);
        delayMicroseconds(5);
    }

    // STOP: SDA LOW → HIGH при SCL HIGH
    pinMode(sda, OUTPUT_OPEN_DRAIN);
    digitalWrite(sda, LOW);
    delayMicroseconds(5);
    digitalWrite(sda, HIGH);
    delayMicroseconds(5);

    // Відпустити лінії й обнулити вихідний регістр. Програмний I2C ядра тягне лінію
    // вниз лише вмиканням виходу (SDA_LOW = GPES) і розраховує, що в регістрі 0.
    // Лишена тут 1 означала б «тягнути вниз» = видавати HIGH: шина не опускалась
    // би ніколи й жоден датчик не відповідав (1.0.8–1.0.10)
    pinMode(sda, INPUT_PULLUP);
    pinMode(scl, INPUT_PULLUP);
    digitalWrite(sda, LOW);
    digitalWrite(scl, LOW);
}

static void busBegin(uint8_t sda, uint8_t scl)
{
    i2cRecover(sda, scl);
    Wire.begin(sda, scl);
    Wire.setClockStretchLimit(1500);   // AHT10 розтягує такт довше за типове
}

// Чи відповідає на шині хоч один пристрій (сканування адрес 0x08..0x77)
static bool busScan()
{
    for (uint8_t a = 0x08; a < 0x78; a++)
    {
        Wire.beginTransmission(a);
        if (Wire.endTransmission() == 0) return true;
    }
    return false;
}

static void sensorsInit()
{
    // Датчики на даху під'єднують заново — дроти SDA/SCL легко переплутати.
    // Якщо на 0/2 тиша, а навпаки хтось відповідає — працюємо навпаки
    busBegin(I2C_SDA, I2C_SCL);
    busDevice = busScan();
    pinsSwapped = false;

    if (!busDevice)
    {
        busBegin(I2C_SCL, I2C_SDA);
        if (busScan())
        {
            busDevice = true;
            pinsSwapped = true;
        }
        else
        {
            busBegin(I2C_SDA, I2C_SCL);
        }
    }

    ahtBeginOk = aht.begin();
    inaBeginOk = ina.begin();
    ina.setMaxCurrentShunt(INA_MAX_CURRENT, INA_SHUNT);

    ahtFails = 0;
    inaFails = 0;

#ifdef DEBUG_NOW
    Serial.printf("AHT10 begin %s, INA226 begin %s\n", ahtBeginOk ? "OK" : "FAIL", inaBeginOk ? "OK" : "FAIL");
#endif
}

void solarBegin()
{
    sensorsInit();
    solarStarted = true;
}

static void readAht()
{
    sensors_event_t hum, temp;

    // Без датчика або при збої — лишаємо останнє добре значення
    if (aht.getEvent(&hum, &temp) &&
        !isnan(temp.temperature) && temp.temperature > -60 && temp.temperature < 90)
    {
        temperature = temp.temperature;
        humidity = hum.relative_humidity;
        ahtFails = 0;
        ahtReadOk = true;
        return;
    }

    ahtReadOk = false;
    if (++ahtFails >= SENSOR_FAILS_REINIT) sensorsInit();
}

static void readIna()
{
    if (ina.isConnected())
    {
        solarVoltage = ina.getBusVoltage();
        solarCurrent = ina.getCurrent_mA();
        inaFails = 0;
        inaReadOk = true;
        return;
    }

    inaReadOk = false;
    if (++inaFails >= SENSOR_FAILS_REINIT) sensorsInit();
}

// Стан датчиків для STATE.value — контролер пише його в журнал (st=…)
uint8_t solarStatus()
{
    return (ahtReadOk    ? SOLAR_ST_AHT_READ  : 0) |
           (inaReadOk    ? SOLAR_ST_INA_READ  : 0) |
           (solarStarted ? SOLAR_ST_I2C       : 0) |
           (ahtBeginOk   ? SOLAR_ST_AHT_BEGIN : 0) |
           (inaBeginOk   ? SOLAR_ST_INA_BEGIN : 0) |
           (pinsSwapped  ? SOLAR_ST_SWAPPED   : 0) |
           (busDevice    ? SOLAR_ST_BUS_DEV   : 0);
}

void solarLoop()
{
    static uint32_t lastAht = 0;
    static uint32_t lastIna = 0;
    static uint32_t lastState = 0;

    if (!solarStarted) return;

    uint32_t now = millis();

    if (now - lastAht >= AHT_INTERVAL || lastAht == 0)
    {
        lastAht = now;
        readAht();
    }

    if (now - lastIna >= INA_INTERVAL || lastIna == 0)
    {
        lastIna = now;
        readIna();
    }

    // Як і стара прошивка — STATE раз на 5 хв і без опитування
    if (!noconfig && now - lastState >= SOLAR_STATE_INTERVAL)
    {
        lastState = now;
        sendState();
    }
}

#endif
