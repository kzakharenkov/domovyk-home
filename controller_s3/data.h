// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DATA
#define DATA
#include <ArduinoJson.h>
#include "sd_manager.h"
#include <Arduino.h>

#define MAX_VALUES 100

#define CONTROL_FILE     "/controls.json"
#define CONTROL_TMP_FILE "/controls.tmp"

extern float lat,lng;
extern char uiLang[3];           // мова: "uk" / "en" (налаштування id 6)
extern char mdnsHostname[33];   // ім'я в мережі: http://<ім'я>.local (налаштування id 5)
extern uint8_t soundVolDay;      // гучність сповіщень удень, % (налаштування id 8)
extern uint8_t soundVolNight;    // і в нічні години, % (id 9)
extern bool mdnsNameSaved;      // id 5 є в settings.json — ім'я вже вибрано, автоматично не міняється
extern char tzPosix[48];        // часовий пояс у форматі POSIX TZ (налаштування id 7), типово — Київ
bool saveLocationSettings(const char* tz, float latitude, float longitude);   // майстер першого входу

// ===== PARAM TYPES =====
enum ParamType {
    PARAM_TEMP = 1,
    PARAM_VOLTAGE = 2,
    PARAM_CURRENT = 3,
    PARAM_POWER = 4,
    PARAM_SWITCH = 5,
    PARAM_PERSENT = 6,
};

// ===== CACHE ENTRY =====
struct ValueEntry {
    uint32_t key;

    float value;
    bool valid;
    bool changes;
    // 🔥 діагностика
    bool online;
    uint8_t failCount;
    uint32_t lastSuccessTs;
};

struct ControlEntry {
    uint32_t key;
    int value;
    int failCount;
    uint32_t lastSuccessTs;
};


extern  ValueEntry cache[MAX_VALUES];
// ===== API =====
ValueEntry* getOrCreateEntry(uint32_t key);
ValueEntry* getEntry(uint32_t key);

void setValue(uint32_t key, float value);
bool getValue(uint32_t key, float& value);

void markFail(uint32_t key);
void processValueTimeout(uint32_t key, uint32_t timeout);
void clearAllCache();
void clearValue(uint32_t key);   // звільнити слот параметра, якого більше немає

// ===== KEY HELPERS =====
uint32_t makeKey(uint32_t deviceKey, const char* paramName);
uint32_t getDeviceKey(uint32_t key);
uint8_t  getParam(uint32_t key);
uint32_t makeDataKey(const char* interface, const char* addr);
void normalizeMac(const char* in, char* out);
float getThresholdByKey(uint32_t key);
bool hasChanges();
void clearChanges();
uint32_t hash32(const char* str);
//Controls
// force — надіслати й тоді, коли значення не змінилось (ручна команда: користувач бачить «увімкнено»,
// а пристрій міг вимкнутись сам — напр. хаб знімає ручне ввімкнення котла через 10 год)
bool setControlValue(uint32_t key, int value, bool force = false);
bool getControlValue(uint32_t key, int& value);
void HandleControlsCache();
bool incrementControlFail(uint32_t key);
bool clearControlEntry(uint32_t key);
uint32_t appIdHash(const char* s);
void loadSettings();
bool tzValid(const char* v);     // перевірка рядка POSIX TZ
bool saveMdnsName(const char* name);   // ім'я mDNS (id 5) у settings.json — після автовибору при конфлікті

bool saveControl(const ControlEntry& entry);
bool parseControl(const String &json, ControlEntry &entry);
bool loadControl(uint32_t key, ControlEntry &entry);
bool deleteControl(uint32_t key);
bool acknowledgeControl(uint32_t key);
void controlNodeAlive(uint32_t key);   // вузол озвався — дослати команду з повільного режиму
void controlResend(uint32_t key);      // пристрій перезапустився — надіслати задане ще раз
#endif
