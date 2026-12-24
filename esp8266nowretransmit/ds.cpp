// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <OneWire.h>
#include "ds.h"
#include "config.h"

// SOLAR: DS18B20 немає, температуру дає AHT10 (solar.cpp)
#ifndef SOLAR

float temperature = NAN;   // до першого вдалого виміру — «немає значення» (контролер не записує NAN)

// Неблокуючий цикл: старт перетворення → читання → пауза
void hangleDsSensor()
{
    static uint8_t state = 0;
    static uint32_t ts = 0;

    switch (state) {

        case 0:
            t_conversion_start(DS_PIN);
            ts = millis();
            state = 1;
            break;

        case 1:
            if (millis() - ts < DS_CONVERSION_TIME) return;
            // при збої читання в temperature лишається останнє вдале значення
            readTemperature18b20(DS_PIN, &temperature);
            state = 2;
            ts = millis();
            break;

        case 2:
            if (millis() - ts < DS_READ_TOUT) return;
            state = 0;
            break;
    }
}

void t_conversion_start(int pin)
{
    OneWire ds(pin);
    ds.reset();
    ds.write(0xCC);  // Skip rom search
    ds.write(0x44);  // start conversion, with parasite power on at the end
}

bool readTemperature18b20(int pin, float *t)
{
    static float lastValid = NAN;

    byte data[9];
    OneWire ds(pin);

    if (!ds.reset()) {
        if (!isnan(lastValid)) *t = lastValid;
        return false;
    }

    ds.write(0xCC);
    ds.write(0xBE);

    for (int i = 0; i < 9; i++) {
        data[i] = ds.read();
    }

    if (ds.crc8(data, 8) != data[8]) {
        if (!isnan(lastValid)) *t = lastValid;
        return false;
    }

    int16_t raw = (data[1] << 8) | data[0];

    if (raw == 0x0550) { // 85.0°C — conversion not ready
        if (!isnan(lastValid)) *t = lastValid;
        return false;
    }

    float temp = raw / 16.0f;
    lastValid = temp;
    *t = temp;
    return true;
}

#ifdef VER3
// Датчик подій: виносний DS18B20 на J3 (може й не бути). Живлення — Q8 (SENS_EN_PIN LOW). Один вимір за
// пробудження: старт ще до радіо, 10-бітна точність (~190 мс замість 750), результат — у пакеті події (val2).
// Сенсора немає — NAN: контролер такі значення не записує
static bool sensPresent = false;
static uint32_t sensConvStart = 0;

#if SENSOR_KIND == SENSOR_LEAK
// Протікання: XKC-Y26-NPN на J3 замість DS18B20. Живлення → пауза на встановлення → LEAK_SAMPLES
// зчитувань, більшість голосів. Вузол між пробудженнями нічого не пам'ятає: шле сирий стан щоразу,
// тривалість рахує контролер (застосунок «Час роботи пристрою»)
static uint8_t leakState = 0;

void sensorBegin()
{
    pinMode(SENS_EN_PIN, OUTPUT);
    digitalWrite(SENS_EN_PIN, LOW);
    pinMode(DS_PIN, INPUT);        // підтяжка — R17 до SENS_VCC
    delay(LEAK_SETTLE_MS);

    uint8_t wet = 0;
    for (uint8_t i = 0; i < LEAK_SAMPLES; i++) {
        if (i) delay(LEAK_SAMPLE_MS);
        if (digitalRead(DS_PIN) == LOW) wet++;
    }
    leakState = wet * 2 > LEAK_SAMPLES ? 1 : 0;
#ifdef DEBUG_NOW
    Serial.printf("Leak: wet %u of %u -> %u\n", wet, LEAK_SAMPLES, leakState);
#endif

    // живлення датчика більше не потрібне (5 мА): знімаємо ще до радіо
    digitalWrite(SENS_EN_PIN, HIGH);
}

uint8_t leakSensorState()
{
    return leakState;
}

float sensorTemperature()
{
    return NAN;
}
#elif SENSOR_KIND == SENSOR_KEYS
// ключниця: sensorBegin() і sensorTemperature() — у keys.cpp
#else
void sensorBegin()
{
    pinMode(SENS_EN_PIN, OUTPUT);
    digitalWrite(SENS_EN_PIN, LOW);
    // Живлення сенсора (і підтяжка DQ R17 — від нього ж) щойно з'явилось. Через 2 мс DS18B20 (клони — тим
    // паче) ще не відповідав на скидання — «сенсора немає» (2026-12-07). 20 мс і до 3 спроб
    delay(20);

    OneWire ds(DS_PIN);
    for (uint8_t i = 0; i < 3 && !sensPresent; i++) {
        if (i) delay(10);
        sensPresent = ds.reset();  // імпульс присутності — сенсор на шині є
    }
    if (!sensPresent) return;

    ds.write(0xCC);
    ds.write(0x4E);                // запис scratchpad: TH, TL, конфігурація
    ds.write(0x00);
    ds.write(0x00);
    ds.write(0x3F);                // 10 біт
    ds.reset();
    ds.write(0xCC);
    ds.write(0x44);                // старт вимірювання
    sensConvStart = millis();
}

float sensorTemperature()
{
    static bool done = false;
    static float t = NAN;
    if (done) return t;
    done = true;
#ifdef DS_DIAG
    if (!sensPresent) return t = -201;               // на старті сенсор не відповів на скидання
#endif
    if (!sensPresent) return t;

    while (millis() - sensConvStart < DS_CONV_10BIT) delay(1);

    // Читання — той самий код, що перевірено діагностичною збіркою (2026-12-07: 22 °C). Збірка з -DDS_DIAG
    // замість NAN кладе код кроку, на якому зламалось (видно як val2 на контролері)
#ifdef DS_DIAG
    #define DS_FAIL(code) return t = (code)
#else
    #define DS_FAIL(code) return t
#endif
    OneWire ds(DS_PIN);
    if (!ds.reset()) DS_FAIL(-202);                  // при читанні сенсор не відповів
    ds.write(0xCC);
    ds.write(0xBE);
    byte d[9];
    bool allFF = true;
    for (int i = 0; i < 9; i++) { d[i] = ds.read(); if (d[i] != 0xFF) allFF = false; }
    if (allFF) DS_FAIL(-203);                        // лінія весь час HIGH: даних немає
    if (ds.crc8(d, 8) != d[8]) DS_FAIL(-204);        // контрольна сума не зійшлась
    int16_t raw = (d[1] << 8) | d[0];
    if (raw == 0x0550) DS_FAIL(-205);                // 85 °C: вимірювання не відбулось
    #undef DS_FAIL
    return t = (raw & ~0x3) / 16.0f;                 // 10 біт: два молодші біти невизначені
}
#endif   // SENSOR_KIND

void sensorEnd()
{
    pinMode(SENS_EN_PIN, OUTPUT);
    digitalWrite(SENS_EN_PIN, HIGH);
}
#endif

#endif
