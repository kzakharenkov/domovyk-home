// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SEC_API
#define SEC_API
#include <Arduino.h>

struct SecuritySettings
{
    String wifiSSID;
    String wifiPassword;

    String otaPin;
    bool allowCustomFw = false;   // OTA образу без підпису релізів (власна збірка); через USB — завжди

    String telegramChatId;
    String telegramToken;
    String GoogleToken;
    String GoogleKey;        // ключ контролера для doPost (?ck=), з майстра Google-таблиці

    String sensorhubHost;    // зовнішній пристрій керування реле, напр. "http://192.168.0.50/api"
    String sensorhubToken;
};

extern SecuritySettings securityCfg;

void loadSecuritySettings();
void saveSecuritySettings();
void securityApiSetup();

#endif
