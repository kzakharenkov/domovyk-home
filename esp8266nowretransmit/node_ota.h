// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NODE_OTA
#define NODE_OTA
#include <Arduino.h>

// OTA вузла: на EspNowOtaPacket вузол тимчасово заходить у Wi-Fi, забирає .bin
// з контролера (GET /api/node/fw?t=<токен>) і перезавантажується. Результат
// переживає перезавантаження в RTC-пам'яті й іде контролеру в MSG_INFO.
// Файл однаковий у esp8266nowretransmit/ і catsensor/ — міняти синхронно.

// Продубльовано з main/espnow_manager.h — має збігатися побайтно
struct __attribute__((packed)) EspNowOtaPacket {
    uint8_t  version;   // 3
    uint8_t  type;      // MSG_OTA
    uint8_t  nodeId;
    uint32_t nonce;

    char     ssid[33];  // від цього поля і до crc — шифрується AES-128-CTR
    char     pass[65];
    uint32_t ip;        // IP контролера
    uint16_t port;
    uint32_t token;
    uint32_t size;      // розмір .bin
    uint8_t  md5[16];
    uint16_t signature;

    uint16_t crc;
};

// Коди результату (MSG_INFO.cmd)
enum OtaResult : uint8_t {
    OTA_OK        = 0,
    OTA_ERR_WIFI  = 1,
    OTA_ERR_HTTP  = 2,   // HTTP / токен / обрив завантаження
    OTA_ERR_FLASH = 3    // MD5 / немає місця
};

// Результат після OTA — broadcast без ACK, тож шлемо кілька разів і не одразу
// після esp_now_init (перший пакет у щойно піднятому радіо легко губиться)
#define OTA_INFO_DELAY   500   // мс після старту ESP-NOW
#define OTA_INFO_REPEATS 3
#define OTA_INFO_GAP     300   // мс між повторами

bool otaAccept(const uint8_t* data, uint8_t len, uint8_t nodeId, const uint8_t* lmk);
void otaRun();                      // не повертається: завершується перезавантаженням
bool otaBootResult(uint8_t& code);  // true — це перший старт після OTA

#endif
