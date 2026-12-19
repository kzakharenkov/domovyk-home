// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// Мережа і секрети voicenode.
// Секрети (Wi-Fi, API-ключ, хеш PIN) — у NVS, простір «net», окремо від commands.json.
// Wi-Fi: клієнт до домашньої мережі; якщо мережу не задано або вона недоступна довше
// NET_AP_DELAY_S — власна відкрита точка «voicenode-XXXX» (192.168.4.1) для налаштування.

#define NET_SSID_MAX   33
#define NET_PASS_MAX   65
#define NET_KEY_MAX    128
#define NET_PIN_LEN    6
#define NET_HOSTNAME   "voicenode"

esp_err_t netInit(void);

// Поточні налаштування (копії)
void netGetSsid(char *out, size_t size);
bool netHasPassword(void);
bool netGetApiKey(char *out, size_t size);    // Groq; false — ключ не задано
bool netGetGoogleKey(char *out, size_t size); // Google AI Studio (озвучення); false — не задано

// Зберегти (порожній рядок / NULL — не змінювати). Wi-Fi перепідключається сам.
esp_err_t netSaveWifi(const char *ssid, const char *pass);
esp_err_t netSaveApiKey(const char *key);
esp_err_t netSaveGoogleKey(const char *key);

// PIN: перевірка (з затримкою після невдалих спроб), зміна, новий випадковий
typedef enum { PIN_OK, PIN_WRONG, PIN_LOCKED } PinResult;
PinResult netCheckPin(const char *pin, int *lockSec);
esp_err_t netSetPin(const char *pin);          // 4..12 цифр
void netResetPin(void);                         // новий випадковий, друкує в консоль

// Стан для сторінки й консолі
typedef struct {
    bool staConnected;
    char ip[16];
    int  rssi;
    bool apActive;
    char apSsid[NET_SSID_MAX];
} NetStatus;
void netGetStatus(NetStatus *st);
