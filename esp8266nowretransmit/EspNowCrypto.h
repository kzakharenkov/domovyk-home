// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

uint32_t generateNonce();

void encryptPayload(uint8_t* data, size_t len,
                    const uint8_t* key,
                    uint32_t nonce);

void decryptPayload(uint8_t* data, size_t len,
                    const uint8_t* key,
                    uint32_t nonce);

uint16_t crc16(const uint8_t* data, size_t len);

// AES-128-CTR (ключ — LMK, IV — nonce). Лише для EspNowOtaPacket: у ньому
// пароль Wi-Fi, а XOR вище з відомим SSID розкривається тривіально.
// Симетрична — та сама функція шифрує й розшифровує.
void aesCtrCrypt(uint8_t* data, size_t len,
                 const uint8_t* key,
                 uint32_t nonce);
