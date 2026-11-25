// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef SEC_API
#define SEC_API
#include <Arduino.h>

struct SecuritySettings
{
    String wifiSSID;
    String wifiPassword;

    String otaPin;

    String telegramChatId;
    String telegramToken;
    String GoogleToken;
    String GoogleKey;        // ключ контролера для doPost (?ck=), з майстра Google-таблиці
    String WeatherToken;

    String sensorhubHost;    // зовнішній пристрій керування реле, напр. "http://192.168.0.50/api"
    String sensorhubToken;
};

extern SecuritySettings securityCfg;

void loadSecuritySettings();
void saveSecuritySettings();
void securityApiSetup();

#endif
