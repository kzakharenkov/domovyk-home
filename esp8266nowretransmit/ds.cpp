// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <Arduino.h>
#include <OneWire.h>
#include "ds.h"
#include "config.h"

// SOLAR: DS18B20 немає, температуру дає AHT10 (solar.cpp)
#ifndef SOLAR

float temperature;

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

#endif
