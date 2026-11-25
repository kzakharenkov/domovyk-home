// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <Arduino.h>
#include "sd_manager.h"
#include "securityApi.h"
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "web_server.h"

SecuritySettings securityCfg;
extern AsyncWebServer server;

void loadSecuritySettings()
{
    File file = SD.open("/security_settings.json");

    if (!file) {
        Serial.println("security_settings.json відсутній");
        return;
    }

    StaticJsonDocument<1024> doc;

    if (deserializeJson(doc, file)) {
        file.close();
        return;
    }

    securityCfg.wifiSSID      = doc["wifi"]["ssid"] | "";
    securityCfg.wifiPassword  = doc["wifi"]["password"] | "";
    securityCfg.otaPin        = doc["security"]["ota_pin"] | "";
    securityCfg.telegramChatId = doc["telegram"]["chatid"] | "";
    securityCfg.telegramToken = doc["telegram"]["token"] | "";
    securityCfg.GoogleToken   = doc["Google"]["token"] | "";
    securityCfg.GoogleKey     = doc["Google"]["key"] | "";
    securityCfg.WeatherToken  = doc["weather"]["token"] | "";
    securityCfg.sensorhubHost  = doc["sensorhub"]["host"] | "";
    securityCfg.sensorhubToken = doc["sensorhub"]["token"] | "";
    // Секрети в Serial не друкуємо

    file.close();
}

void saveSecuritySettings()
{
    StaticJsonDocument<1024> doc;

    JsonObject wifi = doc.createNestedObject("wifi");
    wifi["ssid"] = securityCfg.wifiSSID;
    wifi["password"] = securityCfg.wifiPassword;

    JsonObject sec = doc.createNestedObject("security");
    sec["ota_pin"] = securityCfg.otaPin;

    JsonObject tg = doc.createNestedObject("telegram");
    tg["chatid"] = securityCfg.telegramChatId;
    tg["token"] = securityCfg.telegramToken;

    JsonObject go = doc.createNestedObject("Google");
    go["token"] = securityCfg.GoogleToken;
    if (securityCfg.GoogleKey.length()) go["key"] = securityCfg.GoogleKey;

    JsonObject w = doc.createNestedObject("weather");
    w["token"] = securityCfg.WeatherToken;

    if (securityCfg.sensorhubHost.length()) {
        JsonObject sh = doc.createNestedObject("sensorhub");
        sh["host"]  = securityCfg.sensorhubHost;
        sh["token"] = securityCfg.sensorhubToken;
    }

    // Тут Wi-Fi та всі токени: робочий файл замінюємо лише готовою копією
    File file = SD.open("/security_settings.tmp", FILE_WRITE);
    if (!file)
        return;

    serializeJsonPretty(doc, file);
    file.close();

    sdReplaceFile("/security_settings.tmp", "/security_settings.json");
}

void securityApiSetup()
{
    server.on(
        "/api/security/settings",
        HTTP_GET,
        [](AsyncWebServerRequest* request)
        {
            if (!checkUiAuth(request)) {
                request->send(403);
                return;
            }

            StaticJsonDocument<1024> doc;

            JsonObject wifi = doc.createNestedObject("wifi");
            wifi["ssid"] = securityCfg.wifiSSID;
            wifi["password"] = securityCfg.wifiPassword;

            JsonObject sec = doc.createNestedObject("security");
            sec["ota_pin"] = securityCfg.otaPin;

            JsonObject tg = doc.createNestedObject("telegram");
            tg["chatid"] = securityCfg.telegramChatId;
            tg["token"] = securityCfg.telegramToken;

            JsonObject go = doc.createNestedObject("Google");
            go["token"] = securityCfg.GoogleToken;
            go["key"] = securityCfg.GoogleKey;

            JsonObject w = doc.createNestedObject("weather");
            w["token"] = securityCfg.WeatherToken;

            String out;
            serializeJson(doc, out);

            request->send(200, "application/json", out);
        });

    server.on(
        "/api/security/settings",
        HTTP_POST,
        [](AsyncWebServerRequest* request) {},
        nullptr,
        [](AsyncWebServerRequest* request,
           uint8_t* data,
           size_t len,
           size_t,
           size_t)
        {
            if (!checkUiAuth(request)) {
                request->send(403);
                return;
            }

            StaticJsonDocument<1024> doc;

            if (deserializeJson(doc, data, len)) {
                request->send(400);
                return;
            }

            securityCfg.wifiSSID       = doc["wifi"]["ssid"] | "";
            securityCfg.wifiPassword   = doc["wifi"]["password"] | "";
            securityCfg.otaPin         = doc["security"]["ota_pin"] | "";
            securityCfg.telegramChatId = doc["telegram"]["chatid"] | "";
            securityCfg.telegramToken  = doc["telegram"]["token"] | "";
            securityCfg.GoogleToken    = doc["Google"]["token"] | "";
            securityCfg.GoogleKey      = doc["Google"]["key"] | "";

            saveSecuritySettings();

            request->send(200);
        });
}
