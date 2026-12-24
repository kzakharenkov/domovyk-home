// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ESP8266WiFi.h>
#include <espnow.h>
#include "ds.h"
#include "io.h"
#include "esp_now_manager.h"
#include "provision.h"
#include "node_ota.h"
#include "keys.h"
#include "sniff.h"
#include "explore.h"
#include "config.h"
#ifdef SOLAR
#include "solar.h"
#endif

// Датчик подій: АЦП міряє батарею через дільник R24/R25 (ADC_TOUT — типовий режим)

void setup()
{
#ifdef VER3
    // Утримати живлення самим: імпульс U1 закінчується непередбачувано, а подію треба
    // довести до ACK. Знімає power_off() (LOW після DONE); зависання — скине WDT, R38 відпустить
    power_control(HIGH);
#endif

#ifdef DEBUG_NOW
    Serial.begin(115200);
    Serial.println("Power on:");
#endif

    pinMode(PROVISION_BUTTON, INPUT_PULLUP);

#ifdef VER3
    // Зациклення (модуль знову й знову будить сам себе): радіо не вмикати, одразу вимкнутись.
    // Кнопка провізії — виняток
    quickWakeCheck();
    if (quickWakeSuppressed() && digitalRead(PROVISION_BUTTON) == HIGH)
    {
        Serial.begin(115200);
        Serial.println("Quick wake loop: power off without radio");
        eventDone = true;
        power_off();
    }
#endif

#ifndef VER3  // датчику подій не можна гаяти час одновібратора
    delay(1000);
#else
    sensorBegin();   // виносний датчик на J3: живлення й старт вимірювання ще до радіо
#endif
#ifdef RELAY_EXIST
    init_relay();
#endif

    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    loadConfig();

#ifdef DEBUG_NOW
    Serial.println(" ");
    Serial.print("MAC:");
    Serial.println(WiFi.macAddress());
    Serial.print("Node id:");
    Serial.println(cfg.nodeId);
#endif

    esp_now_start();

    // Перший старт після OTA — повідомити контролеру результат і нову версію
    uint8_t otaResult;
    if (otaBootResult(otaResult) && !noconfig)
    {
        scheduleOtaReport(otaResult);   // і ще раз — з відповідями на перші опитування
        delay(OTA_INFO_DELAY);
        for (uint8_t i = 0; i < OTA_INFO_REPEATS; i++)
        {
            if (i > 0) delay(OTA_INFO_GAP);
            sendInfo(otaResult);
        }
    }

#ifdef VER1
    // Реле стартує вимкненим (relayState = true — ВИКЛ, active-low). Стан — одразу, не чекаючи опитування
    // (до 5 хв): контролер звірить його із заданим і за потреби повторить команду (2026-12-08).
    // Температура ще не виміряна — NAN, контролер її не запише
    if (!noconfig) sendState();
#endif
}

void loop()
{
    provisionMode();
    hangleAction();
#ifdef EVENT_FORWARD
    forwardLoop();
#endif
#ifdef EXPLORE
    exploreLoop();
#endif
#ifdef SNIFF_DIAG
    sniffLoop();
#endif

#ifdef SOLAR
    // I2C (і разом з ним SDA на GPIO0) — лише після вікна провізії й відпущеної кнопки
    if (!solarStarted && millis() > PROVISION_WINDOW && !provisioningStarted &&
        digitalRead(PROVISION_BUTTON) == HIGH)
        solarBegin();

    solarLoop();
#elif defined(DS_DEFINED) && !defined(VER3)   // датчик подій міряє один раз — sensorTemperature()
    hangleDsSensor();
#endif

#ifdef VER3  // Датчик подій: надіслати стан і вимкнутись
    sendEvent(getEventState());
#ifdef KEYS_DEFINED
    keysLoop();      // ключниця з DS18B20: звільнити слоти за CMD_KEY_FREE, поки не вимкнулись
#endif
    // Підтвердження нового ключа провізії могло прийти, поки чекали ACK події: provisionMode() його
    // запише (commitPendingKey) — раніше датчик вимикався й лишався на старому ключі (Encryption error)
    provisionMode();
    power_off();
#endif
}
