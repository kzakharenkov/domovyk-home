// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <Updater.h>
#include <espnow.h>
#include "node_ota.h"
#include "esp_now_manager.h"
#include "EspNowCrypto.h"

#define OTA_WIFI_TIMEOUT     20000  // мс на підключення до Wi-Fi
#define OTA_HTTP_TIMEOUT     10000  // мс на відповідь / шматок даних
#define OTA_DOWNLOAD_TIMEOUT 60000  // мс на все завантаження

// RTC user memory у блоках по 4 байти; перші 128 байт займає eboot (OTA ядра)
#define OTA_RTC_OFFSET 32
#define OTA_RTC_MAGIC  0x4F544131

struct OtaRtc {
    uint32_t magic;
    uint32_t code;
};

static EspNowOtaPacket otaPkt;   // розшифрований; облікові дані живуть лише тут

// Перевіряє й розшифровує команду OTA. Викликається з callback прийому
bool otaAccept(const uint8_t* data, uint8_t len, uint8_t nodeId, const uint8_t* lmk)
{
    if (len != sizeof(EspNowOtaPacket)) return false;

    EspNowOtaPacket p;
    memcpy(&p, data, len);

    if (p.version != 3 || p.type != MSG_OTA || p.nodeId != nodeId) return false;

    uint16_t crc = p.crc;
    p.crc = 0;
    if (crc != crc16((uint8_t*)&p, sizeof(p))) return false;

    aesCtrCrypt((uint8_t*)p.ssid,
                offsetof(EspNowOtaPacket, crc) - offsetof(EspNowOtaPacket, ssid),
                lmk, p.nonce);

    bool ok = p.signature == 0xBEEF;
    if (ok) {
        p.ssid[sizeof(p.ssid) - 1] = '\0';
        p.pass[sizeof(p.pass) - 1] = '\0';
        memcpy(&otaPkt, &p, sizeof(p));
    }

    memset(&p, 0, sizeof(p));
    return ok;
}

// Запам'ятовує результат у RTC (переживає ESP.restart) і перезавантажується
static void otaFinish(uint8_t code)
{
#ifdef DEBUG_NOW
    Serial.printf("OTA result %u\n", code);
    Serial.flush();
#endif
    memset(&otaPkt, 0, sizeof(otaPkt));
    WiFi.disconnect(true);

    OtaRtc r = { OTA_RTC_MAGIC, code };
    ESP.rtcUserMemoryWrite(OTA_RTC_OFFSET, (uint32_t*)&r, sizeof(r));

    delay(100);
    ESP.restart();
    while (true) delay(100);
}

void otaRun()
{
    esp_now_deinit();

    WiFi.persistent(false);   // облікові дані не пишемо у flash
    WiFi.mode(WIFI_STA);
    WiFi.begin(otaPkt.ssid, otaPkt.pass);

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - start > OTA_WIFI_TIMEOUT) otaFinish(OTA_ERR_WIFI);
        delay(100);
    }

    char url[72];
    snprintf(url, sizeof(url), "http://%s:%u/api/node/fw?t=%08lx",
             IPAddress(otaPkt.ip).toString().c_str(),
             otaPkt.port,
             (unsigned long)otaPkt.token);

    WiFiClient client;
    HTTPClient http;
    http.setTimeout(OTA_HTTP_TIMEOUT);

    if (!http.begin(client, url)) otaFinish(OTA_ERR_HTTP);

    if (http.GET() != HTTP_CODE_OK || http.getSize() != (int)otaPkt.size) {
        http.end();
        otaFinish(OTA_ERR_HTTP);
    }

    if (!Update.begin(otaPkt.size)) {
        http.end();
        otaFinish(OTA_ERR_FLASH);
    }

    char md5[33];
    for (uint8_t i = 0; i < 16; i++) sprintf(md5 + i * 2, "%02x", otaPkt.md5[i]);
    Update.setMD5(md5);

    WiFiClient* stream = http.getStreamPtr();
    uint8_t buf[512];
    uint32_t written = 0;
    start = millis();

    while (written < otaPkt.size && millis() - start < OTA_DOWNLOAD_TIMEOUT) {
        size_t avail = stream->available();
        if (avail) {
            size_t n = stream->readBytes(buf, avail < sizeof(buf) ? avail : sizeof(buf));
            if (Update.write(buf, n) != n) break;
            written += n;
        }
        else if (!http.connected()) break;
        else delay(1);
    }
    http.end();

    if (written != otaPkt.size) otaFinish(OTA_ERR_HTTP);
    if (!Update.end()) otaFinish(OTA_ERR_FLASH);   // зокрема, MD5 не збігся

    otaFinish(OTA_OK);
}

bool otaBootResult(uint8_t& code)
{
    OtaRtc r;
    if (!ESP.rtcUserMemoryRead(OTA_RTC_OFFSET, (uint32_t*)&r, sizeof(r))) return false;
    if (r.magic != OTA_RTC_MAGIC) return false;

    code = (uint8_t)r.code;

    r.magic = 0;
    ESP.rtcUserMemoryWrite(OTA_RTC_OFFSET, (uint32_t*)&r, sizeof(r));
    return true;
}
