// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <EEPROM.h>
#include "esp_now_manager.h"
#include "provision.h"
#include "io.h"
#include "config.h"
#ifdef SOLAR
#include "solar.h"
#endif

DeviceConfig cfg;

bool provisioningStarted = false;
bool noconfig = false;

void loadConfig()
{
    EEPROM.begin(EEPROM_SIZE);
    EEPROM.get(0, cfg);

    if (cfg.valid != 0xA5) {
        Serial.println("No config → provisioning required");
        memset(&cfg, 0, sizeof(cfg));
        noconfig = true;
    }
}

void saveConfig()
{
    cfg.valid = 0xA5;

    EEPROM.put(0, cfg);
    EEPROM.commit();

    Serial.println("Config saved");
    noconfig = false;
}

// Новий ключ провізії. Поки контролер ним не скористався, вузол працює зі старим:
// випадкове натискання (чи завислий I2C на спільному з кнопкою GPIO0) більше не
// відрізає вузол від контролера. У EEPROM ключ іде з першим пакетом контролера,
// який він розшифрував (onReceive → pendingKeyConfirmed)
uint8_t pendingLmk[16];
bool pendingKey = false;
volatile bool pendingKeyConfirmed = false;

const uint8_t* helloKey()
{
    return pendingKey ? pendingLmk : cfg.lmk;
}

static void commitPendingKey()
{
    if (!pendingKeyConfirmed) return;

    memcpy(cfg.lmk, pendingLmk, 16);
    saveConfig();

    pendingKey = false;
    pendingKeyConfirmed = false;
    Serial.println("Provisioning: новий ключ підтверджено");
}

void provisionMode()
{
    static uint32_t lastHello = 0;
    static uint32_t pressStart = 0;

    commitPendingKey();

#ifdef SOLAR
    // Після старту I2C GPIO0 — це SDA, не кнопка
    if (solarStarted && !provisioningStarted) return;
#endif

    bool pressed = digitalRead(PROVISION_BUTTON) == LOW;

    // кнопка натиснута
    if (pressed)
    {
        // початок натискання
        if (pressStart == 0)
        {
            pressStart = millis();
#ifdef VER3
            power_control(HIGH);   // одновібратора на провізію не вистачить — утримати живлення
#endif
        }

        // довге натискання (2 с): новий ключ і nodeId
        if (!provisioningStarted && millis() - pressStart > 2000)
        {
            Serial.println("Provisioning START");

            generateKey(pendingLmk);
            cfg.nodeId = (ESP.getChipId() % 254) + 1;

            if (noconfig)
            {
                // старого ключа немає — втрачати нічого, зберігаємо одразу
                memcpy(cfg.lmk, pendingLmk, 16);
                saveConfig();
            }
            else
            {
                pendingKey = true;
                pendingKeyConfirmed = false;
            }

            provisioningStarted = true;
            lastHello = 0; // щоб одразу відправити
        }

        // відправка hello
        if (provisioningStarted && millis() - lastHello > 2000)
        {
            sendHello();
            lastHello = millis();

#ifdef DEBUG_NOW
            Serial.println("Send hello");
#endif
        }
    }
    else
    {
        // кнопка відпущена → скидання стану
        if (provisioningStarted)
        {
            Serial.println("Provisioning STOP");
        }

        pressStart = 0;
        provisioningStarted = false;
    }
}

uint32_t genRandom32()
{
    return ((uint32_t)os_random() << 16) | os_random();
}

void generateKey(uint8_t* key)
{
    for (int i = 0; i < 16; i += 4) {
        uint32_t r = genRandom32();
        memcpy(&key[i], &r, 4);
        yield(); // важливо для ESP8266
    }
}
