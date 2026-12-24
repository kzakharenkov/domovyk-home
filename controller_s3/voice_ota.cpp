// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <MD5Builder.h>
#include <LittleFS.h>
#include "core.h"
#include "web.h"
#include "voice_ota.h"

// OTA Клавдії (voicenode, ESP32-S3) — за зразком вузлів ESP-NOW (node_ota.cpp), але нода питає сама:
//  - update.html → POST /api/voice/fw/upload (PIN): образ → /fw/voicenode.bin, опис → /fw/voicenode.json
//    (версія й назва проєкту — з esp_app_desc_t усередині образу, розмір, MD5);
//  - «Оновити Клавдію» → POST /api/voice/fw/start (PIN): прапорець go (лише в ОЗП);
//  - Клавдія раз на хвилину: GET /api/voice/fw/info?v=<її версія>&st=<стан>[&p=%][&e=помилка] —
//    контролер запам'ятовує її версію й стан для сторінки; при go й іншій версії вона забирає
//    GET /api/voice/fw і звіряє розмір і MD5. go знімається, щойно Клавдія доповіла версію образу.
// info й сам образ — без PIN, як і інші /api/*, якими користується Клавдія: образ не секретний,
// а підмінити його можна лише з PIN.

extern AsyncWebServer server;
extern String uiToken;

#define VOICE_FW_DIR   "/fw"
#define VOICE_FW_PATH  "/fw/voicenode.bin"
#define VOICE_FW_TMP   "/fw/voicenode.tmp"
#define VOICE_FW_META  "/fw/voicenode.json"
#define VOICE_FW_MTMP  "/fw/voicenode_m.tmp"
#define VOICE_FW_MAX   (3584UL * 1024)   // розділи ota_0 / ota_1 Клавдії — по 3,5 МБ
#define VOICE_FW_CHUNK 2048              // байт за одне читання файлу при віддачі
#define VOICE_FW_LOCK  50                // мс чекання SdLock у задачі AsyncTCP
#define VOICE_CHIP_S3  9                 // esp_image_header_t.chip_id для ESP32-S3

// Заголовок образу ESP-IDF: esp_image_header_t (24 байти) + заголовок першого сегмента (8),
// далі esp_app_desc_t: magic, secure_version, reserv1[2], version[32], project_name[32]
#define APP_DESC_OFF   0x20
#define APP_DESC_MAGIC 0xABCD5432UL
#define APP_HEAD_LEN   (APP_DESC_OFF + 0x50)

struct VoiceFwMeta {
    bool     ok;
    char     version[32];
    uint32_t size;
    char     md5[33];
};

static VoiceFwMeta fw;                  // опис образу у флеші
static volatile bool fwGo = false;      // користувач натиснув «Оновити»

// Що Клавдія доповіла останнім запитом info
static char     nodeVer[32]  = "";
static char     nodeState[12] = "";
static char     nodeErr[24]  = "";
static int      nodeProgress = -1;
static uint32_t nodeSeenMs   = 0;
static char     nodeIp[16]   = "";

// Завантаження з update.html (у задачі AsyncTCP)
static File       upFile;
static MD5Builder upMd5;
static uint32_t   upSize = 0;
static bool       upOk = false;
static uint8_t    upHead[APP_HEAD_LEN];
static char       upMd5Hex[33];

static void sendErr(AsyncWebServerRequest* request, int code, const char* msg)
{
    StaticJsonDocument<192> doc;
    doc["error"] = msg;
    String out;
    serializeJson(doc, out);
    request->send(code, "application/json", out);
}

// Лише друковані ASCII без лапок і слешів — рядки від ноди йдуть у JSON і на сторінку
static void copyParam(AsyncWebServerRequest* request, const char* name, char* out, size_t size)
{
    out[0] = 0;
    if (!request->hasParam(name)) return;
    const String& v = request->getParam(name)->value();
    size_t n = 0;
    for (size_t i = 0; i < v.length() && n < size - 1; i++) {
        char c = v[i];
        if (c > ' ' && c <= '~' && c != '"' && c != '\\' && c != '<' && c != '>') out[n++] = c;
    }
    out[n] = 0;
}

static void loadMeta()
{
    fw.ok = false;
    SdLock lock;
    if (!lock || !LittleFS.exists(VOICE_FW_META) || !LittleFS.exists(VOICE_FW_PATH)) return;
    File f = LittleFS.open(VOICE_FW_META);
    if (!f) return;
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) return;
    strlcpy(fw.version, doc["version"] | "", sizeof(fw.version));
    strlcpy(fw.md5, doc["md5"] | "", sizeof(fw.md5));
    fw.size = doc["size"] | 0;
    fw.ok = fw.version[0] && strlen(fw.md5) == 32 && fw.size > 0;
}

static bool saveMeta(const char* version, uint32_t size, const char* md5)
{
    StaticJsonDocument<256> doc;
    doc["version"] = version;
    doc["size"] = size;
    doc["md5"] = md5;
    File f = LittleFS.open(VOICE_FW_MTMP, FILE_WRITE);
    if (!f) return false;
    serializeJson(doc, f);
    f.close();
    return sdReplaceFile(VOICE_FW_MTMP, VOICE_FW_META);
}

static void handleUploadChunk(AsyncWebServerRequest* request, String filename,
                              size_t index, uint8_t* data, size_t len, bool final)
{
    if (index == 0) {
        upOk = false;
        upSize = 0;
        upFile = File();
        memset(upHead, 0, sizeof(upHead));

        bool tokenOk = uiToken.length() > 0 &&
                       request->hasParam("token") &&
                       request->getParam("token")->value() == uiToken;
        if (!tokenOk) return;

        if (!LittleFS.exists(VOICE_FW_DIR)) LittleFS.mkdir(VOICE_FW_DIR);
        upFile = LittleFS.open(VOICE_FW_TMP, FILE_WRITE);
        if (!upFile) return;
        upMd5.begin();
    }

    if (!upFile) return;

    if (upSize + len > VOICE_FW_MAX || upFile.write(data, len) != len) {
        upFile.close();
        upFile = File();
        return;
    }

    if (upSize < APP_HEAD_LEN) {
        size_t n = min((size_t)(APP_HEAD_LEN - upSize), len);
        memcpy(upHead + upSize, data, n);
    }
    upMd5.add(data, len);
    upSize += len;

    if (final) {
        upFile.close();
        upFile = File();
        upMd5.calculate();
        upMd5.getChars(upMd5Hex);
        upOk = true;
    }
}

static void handleUploadDone(AsyncWebServerRequest* request)
{
    if (!checkUiAuth(request)) return;

    if (!upOk) { LittleFS.remove(VOICE_FW_TMP); sendErr(request, 400, "Файл не прийнято (завеликий або помилка запису)"); return; }

    uint32_t magic;
    memcpy(&magic, upHead + APP_DESC_OFF, 4);
    uint16_t chip = upHead[12] | (upHead[13] << 8);
    char version[33], project[33];
    memcpy(version, upHead + APP_DESC_OFF + 0x10, 32); version[32] = 0;
    memcpy(project, upHead + APP_DESC_OFF + 0x30, 32); project[32] = 0;

    if (upHead[0] != 0xE9 || magic != APP_DESC_MAGIC || chip != VOICE_CHIP_S3 || strcmp(project, "voicenode")) {
        LittleFS.remove(VOICE_FW_TMP);
        sendErr(request, 400, "Це не прошивка Клавдії (потрібен voicenode.bin з voicenode/build)");
        return;
    }

    if (!sdReplaceFile(VOICE_FW_TMP, VOICE_FW_PATH) || !saveMeta(version, upSize, upMd5Hex)) {
        sendErr(request, 500, "Помилка запису файлу");
        return;
    }
    strlcpy(fw.version, version, sizeof(fw.version));
    strlcpy(fw.md5, upMd5Hex, sizeof(fw.md5));
    fw.size = upSize;
    fw.ok = true;
    fwGo = false;
    debugLog(LOG_CORE, "[Клавдія OTA] образ %s (%lu Б) збережено", version, (unsigned long)upSize);

    StaticJsonDocument<128> doc;
    doc["ok"] = true;
    doc["version"] = fw.version;
    doc["size"] = fw.size;
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

const char* voiceNodeIp() { return nodeIp; }

void setupVoiceOtaApi()
{
    loadMeta();

    server.on("/api/voice/fw/upload", HTTP_POST, handleUploadDone, handleUploadChunk);

    server.on("/api/voice/fw/start", HTTP_POST, [](AsyncWebServerRequest* request) {
        if (!checkUiAuth(request)) return;
        if (!fw.ok) { sendErr(request, 409, "Спершу завантажте прошивку Клавдії"); return; }
        fwGo = true;
        nodeErr[0] = 0;
        debugLog(LOG_CORE, "[Клавдія OTA] оновлення до %s запитано", fw.version);
        request->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/voice/fw/cancel", HTTP_POST, [](AsyncWebServerRequest* request) {
        if (!checkUiAuth(request)) return;
        fwGo = false;
        request->send(200, "application/json", "{\"ok\":true}");
    });

    // Для update.html: образ у флеші, запит оновлення, що доповіла Клавдія
    server.on("/api/voice/fw/status", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkUiAuth(request)) return;
        StaticJsonDocument<512> doc;
        if (fw.ok) {
            doc["file"]["version"] = fw.version;
            doc["file"]["size"] = fw.size;
        } else {
            doc["file"] = nullptr;
        }
        doc["go"] = (bool)fwGo;
        if (nodeSeenMs) {
            JsonObject n = doc.createNestedObject("node");
            n["version"] = nodeVer;
            n["state"] = nodeState;
            n["p"] = nodeProgress;
            n["err"] = nodeErr;
            n["ip"] = nodeIp;
            n["ago"] = (millis() - nodeSeenMs) / 1000;
        } else {
            doc["node"] = nullptr;
        }
        String out;
        serializeJson(doc, out);
        request->send(200, "application/json", out);
    });

    // Запит Клавдії раз на хвилину: її версія й стан → що є на контролері й чи оновлюватись
    server.on("/api/voice/fw/info", HTTP_GET, [](AsyncWebServerRequest* request) {
        char st[12];
        copyParam(request, "v", nodeVer, sizeof(nodeVer));
        copyParam(request, "st", st, sizeof(st));
        copyParam(request, "e", nodeErr, sizeof(nodeErr));
        strlcpy(nodeState, st[0] ? st : "idle", sizeof(nodeState));
        nodeProgress = request->hasParam("p") ? request->getParam("p")->value().toInt() : -1;
        strlcpy(nodeIp, request->client()->remoteIP().toString().c_str(), sizeof(nodeIp));
        nodeSeenMs = millis();

        // Клавдія вже на версії образу — запит виконано
        if (fwGo && fw.ok && !strcmp(nodeVer, fw.version) && strcmp(nodeState, "dl")) {
            fwGo = false;
            debugLog(LOG_CORE, "[Клавдія OTA] оновлено до %s", fw.version);
        }
        if (fwGo && !strcmp(nodeState, "err") && nodeErr[0])
            debugLog(LOG_CORE, "[Клавдія OTA] помилка: %s", nodeErr);

        if (!fw.ok) { request->send(404, "application/json", "{\"error\":\"no image\"}"); return; }
        StaticJsonDocument<192> doc;
        doc["version"] = fw.version;
        doc["size"] = fw.size;
        doc["md5"] = fw.md5;
        doc["go"] = (bool)fwGo;
        String out;
        serializeJson(doc, out);
        request->send(200, "application/json", out);
    });

    // Сам образ — шматками, кожен під SdLock з коротким тайм-аутом (BUG-12, як /api/node/fw)
    server.on("/api/voice/fw", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!fw.ok) { request->send(404, "text/plain", "no image"); return; }
        uint32_t size = fw.size;
        AsyncWebServerResponse* r = request->beginResponse(
            "application/octet-stream", size,
            [size](uint8_t* buf, size_t maxLen, size_t index) -> size_t
            {
                if (index >= size) return 0;

                SdLock sdGuard(VOICE_FW_LOCK);
                if (!sdGuard) return RESPONSE_TRY_AGAIN;

                File f = LittleFS.open(VOICE_FW_PATH, FILE_READ);
                if (!f) return 0;

                size_t want = size - index;
                if (want > maxLen) want = maxLen;
                if (want > VOICE_FW_CHUNK) want = VOICE_FW_CHUNK;

                size_t n = f.seek(index) ? f.read(buf, want) : 0;
                f.close();
                return n;
            });
        r->addHeader("x-MD5", fw.md5);
        request->send(r);
        debugLog(LOG_CORE, "[Клавдія OTA] віддаю образ %s", fw.version);
    });
}
