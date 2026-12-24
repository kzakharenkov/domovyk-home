// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <MD5Builder.h>
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "EspNowCrypto.h"
#include "securityApi.h"

extern AsyncWebServer server;
extern String uiToken;

#define NODE_FW_DIR "/fw"
#define NODE_FW_CHUNK 2048          // байт за одне читання файлу при віддачі .bin
#define NODE_FW_LOCK_TIMEOUT 50     // мс чекання SdLock у задачі AsyncTCP

// ===== Слоти в RAM =====
// Заповнює й гасить слот loop()/обробник HTTP, читає callback прийому ESP-NOW.
// active виставляється останнім, після готового пакета, і знімається першим.

struct NodeOtaJob {
    volatile bool active;
    uint8_t  nodeId;
    uint32_t token;
    uint32_t size;          // розмір .bin
    char     md5[33];
    bool     sendNow;       // loop() відправить одразу
    volatile bool served;   // файл віддано — далі лише чекаємо MSG_INFO
    uint32_t servedTs;
    uint32_t lastTx;
    EspNowOtaPacket pkt;
};

struct NodeInfoJob {
    volatile bool active;
    uint8_t  nodeId;
    bool     sendNow;
    uint32_t lastTx;
    EspNowPacketV3 pkt;
};

static NodeOtaJob otaJob;
static NodeInfoJob infoJob;

// Результат, який loop() має записати в devices.json (таймаут з loop або з HTTP)
static uint8_t pendingTimeoutNode = 0;

static const char* variantName(uint8_t v)
{
    switch (v) {
        case NODE_VARIANT_THERMOSTAT: return "thermostat";
        case NODE_VARIANT_DOOR:       return "door";
        case NODE_VARIANT_SOLAR:      return "solar";
        case NODE_VARIANT_LEAK:       return "leak";
        case NODE_VARIANT_KEYS:       return "keys";
        case NODE_VARIANT_CATSENSOR:  return "catsensor";
    }
    return "";
}

// ===== devices.json =====

struct NodeRecord {
    bool     found = false;
    uint8_t  lmk[16];
    bool     lmkOk = false;
    uint8_t  viaId = 0;
    char     variant[16] = "";
    uint32_t freeKb = 0;
};

static NodeRecord readNodeRecord(uint8_t nodeId)
{
    NodeRecord r;

    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            if (r.found) return;

            StaticJsonDocument<128> filter;
            filter["interface"] = true;
            filter["nodeid"] = true;
            filter["lmk"] = true;
            filter["viaId"] = true;
            filter["fw"]["variant"] = true;
            filter["fw"]["free"] = true;

            StaticJsonDocument<384> doc;
            if (deserializeJson(doc, objJson,
                                DeserializationOption::Filter(filter))) return;

            if (strcmp(doc["interface"] | "", "ESP") != 0) return;
            if ((uint8_t)(doc["nodeid"] | 0) != nodeId) return;

            r.found = true;
            r.lmkOk = hexToBytes(doc["lmk"] | "", r.lmk, 16);
            r.viaId = doc["viaId"] | 0;
            strlcpy(r.variant, doc["fw"]["variant"] | "", sizeof(r.variant));
            r.freeKb = doc["fw"]["free"] | 0;
        });

    return r;
}

// Оновлює devices.json → fw вузла. info == nullptr — лише поле ota
static void writeNodeFw(uint8_t nodeId, const EspNowPacketV3* info, const char* ota)
{
    SdLock sdGuard;
    if (!sdGuard) return;

    File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
    if (!out) return;

    out.print("{\"devices\":[");
    bool first = true;
    bool changed = false;

    bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson){

        StaticJsonDocument<2048> doc;
        if (deserializeJson(doc, objJson) || doc.overflowed()) {
            sdCopyRawObject(out, objJson, first);
            return;
        }

        if (strcmp(doc["interface"] | "", "ESP") == 0 &&
            (uint8_t)(doc["nodeid"] | 0) == nodeId)
        {
            JsonObject fw = doc["fw"].isNull()
                ? doc.createNestedObject("fw")
                : doc["fw"].as<JsonObject>();

            if (info) {
                uint32_t ver = (uint32_t)info->fvalue[0];
                char verStr[12];
                snprintf(verStr, sizeof(verStr), "%u.%u.%u",
                         (unsigned)(ver / 10000), (unsigned)(ver / 100 % 100), (unsigned)(ver % 100));

                fw["variant"] = variantName(info->value);
                fw["ver"] = verStr;
                fw["flash"] = (uint32_t)info->fvalue[1];
                fw["free"] = (uint32_t)info->fvalue[2];
                fw["ts"] = (uint32_t)time(nullptr);
            }
            if (ota) fw["ota"] = ota;

            if (!doc.overflowed()) changed = true;
        }

        if (doc.overflowed()) {
            sdCopyRawObject(out, objJson, first);
            return;
        }

        if (!first) out.print(",");
        first = false;
        serializeJson(doc, out);
    });

    out.print("]}");
    out.close();

    if (!changed) {
        LittleFS.remove("/devices_tmp.json");
        return;
    }

    sdReplaceFile("/devices_tmp.json", "/devices.json", readOk);
}

// ===== ESP-NOW =====

void nodeOtaOnRx(uint8_t nodeId)
{
    uint32_t now = millis();

    if (otaJob.active && !otaJob.served && otaJob.nodeId == nodeId &&
        now - otaJob.lastTx > 1000)
    {
        otaJob.lastTx = now;
        sendBroadcast((const uint8_t*)&otaJob.pkt, sizeof(otaJob.pkt));
    }

    if (infoJob.active && infoJob.nodeId == nodeId &&
        now - infoJob.lastTx > 1000)
    {
        infoJob.lastTx = now;
        sendBroadcast((const uint8_t*)&infoJob.pkt, sizeof(infoJob.pkt));
    }
}

void nodeOtaOnInfo(const EspNowPacketV3& pkt)
{
    const char* ota = nullptr;
    char otaBuf[12];

    // Код результату приходить лише після OTA; помилка може бути й до
    // завантаження (немає Wi-Fi)
    if (otaJob.active && otaJob.nodeId == pkt.nodeId &&
        (otaJob.served || pkt.cmd != 0))
    {
        otaJob.active = false;

        if (pkt.cmd == 0) ota = "ok";
        else {
            snprintf(otaBuf, sizeof(otaBuf), "err:%u", pkt.cmd);
            ota = otaBuf;
        }
        debugLog(LOG_ESPNOW, "Node OTA node=%u: %s", pkt.nodeId, ota);
    }

    if (infoJob.active && infoJob.nodeId == pkt.nodeId)
        infoJob.active = false;

    writeNodeFw(pkt.nodeId, &pkt, ota);
}

bool nodeOtaBusy()
{
    return otaJob.active;
}

void nodeOtaLoop()
{
    uint32_t now = millis();

    if (otaJob.active && otaJob.sendNow) {
        otaJob.sendNow = false;
        otaJob.lastTx = now;
        sendBroadcast((const uint8_t*)&otaJob.pkt, sizeof(otaJob.pkt));
        debugLog(LOG_ESPNOW, "Node OTA node=%u: CMD_OTA", otaJob.nodeId);
    }

    if (infoJob.active && infoJob.sendNow) {
        infoJob.sendNow = false;
        infoJob.lastTx = now;
        sendBroadcast((const uint8_t*)&infoJob.pkt, sizeof(infoJob.pkt));
    }

    if (otaJob.active && otaJob.served &&
        now - otaJob.servedTs > NODE_OTA_CONFIRM_TIMEOUT)
    {
        otaJob.active = false;
        pendingTimeoutNode = otaJob.nodeId;
    }

    if (pendingTimeoutNode) {
        uint8_t id = pendingTimeoutNode;
        pendingTimeoutNode = 0;
        debugLog(LOG_ESPNOW, "Node OTA node=%u: timeout", id);
        writeNodeFw(id, nullptr, "err:timeout");
    }
}

// ===== Підготовка команди OTA =====

static void fillRandom(uint8_t* p, size_t len)
{
    for (size_t i = 0; i < len; i++) p[i] = (uint8_t)esp_random();
}

static void prepareOtaPacket(EspNowOtaPacket& p, uint8_t nodeId, const uint8_t* lmk,
                             uint32_t token, uint32_t size, const uint8_t* md5)
{
    // хвости полів — випадкові байти, а не нулі (не дають відомого відкритого тексту)
    fillRandom((uint8_t*)&p, sizeof(p));

    p.version = 3;
    p.type = MSG_OTA;
    p.nodeId = nodeId;
    p.nonce = generateNonce();

    strlcpy(p.ssid, securityCfg.wifiSSID.c_str(), sizeof(p.ssid));
    strlcpy(p.pass, securityCfg.wifiPassword.c_str(), sizeof(p.pass));
    p.ip = (uint32_t)WiFi.localIP();
    p.port = 80;
    p.token = token;
    p.size = size;
    memcpy(p.md5, md5, 16);
    p.signature = 0xBEEF;

    aesCtrCrypt((uint8_t*)p.ssid,
                offsetof(EspNowOtaPacket, crc) - offsetof(EspNowOtaPacket, ssid),
                lmk, p.nonce);

    p.crc = 0;
    p.crc = crc16((uint8_t*)&p, sizeof(p));
}

// ===== Прийом .bin =====
// Одне завантаження за раз: стан у static. Маркер "CLDLS-NODE:<name>;"
// шукаємо потоково, тож він може розірватися між шматками.

static const char FW_MARK[] = "CLDLS-NODE:";

static File     upFile;
static MD5Builder upMd5;
static uint32_t upSize = 0;
static uint8_t  upNode = 0;
static bool     upOk = false;
static uint8_t  upMarkPos = 0;
static char     upMarkName[16];
static uint8_t  upMarkLen = 0;
static bool     upMarkFound = false;
static uint8_t  upMd5Raw[16];
static char     upMd5Hex[33];

static void scanMarker(const uint8_t* data, size_t len)
{
    const uint8_t prefixLen = sizeof(FW_MARK) - 1;

    for (size_t i = 0; i < len && !upMarkFound; i++) {
        char c = (char)data[i];

        if (upMarkPos < prefixLen) {
            if (c == FW_MARK[upMarkPos]) upMarkPos++;
            else upMarkPos = (c == FW_MARK[0]) ? 1 : 0;
            continue;
        }

        if (c == ';' && upMarkLen > 0) {
            upMarkName[upMarkLen] = '\0';
            upMarkFound = true;
        }
        else if (upMarkLen < sizeof(upMarkName) - 1 && isalnum((unsigned char)c)) {
            upMarkName[upMarkLen++] = c;
        }
        else {
            upMarkPos = 0;
            upMarkLen = 0;
        }
    }
}

static void fwPath(char* buf, size_t len, uint8_t nodeId, bool tmp)
{
    snprintf(buf, len, NODE_FW_DIR "/node_%u.bin%s", nodeId, tmp ? ".upl" : "");
}

static void sendJsonError(AsyncWebServerRequest* request, int code, const char* msg)
{
    String body = "{\"error\":\"";
    body += msg;
    body += "\"}";
    request->send(code, "application/json", body);
}

static uint8_t nodeParam(AsyncWebServerRequest* request)
{
    if (!request->hasParam("node")) return 0;
    return (uint8_t)request->getParam("node")->value().toInt();
}

// Образи попередніх оновлень лишались у флеші (по ~300 КБ на вузол); на сьомому вузлі LittleFS
// заповнився і новий файл уже не записувався — «Файл не прийнято» (2026-12-21)
static void clearOldImages()
{
    File dir = LittleFS.open(NODE_FW_DIR);
    if (!dir || !dir.isDirectory()) return;

    char names[16][40];
    uint8_t count = 0;
    for (File f = dir.openNextFile(); f && count < 16; f = dir.openNextFile()) {
        if (!f.isDirectory())
            snprintf(names[count++], sizeof(names[0]), NODE_FW_DIR "/%s", f.name());
        f.close();
    }
    dir.close();

    for (uint8_t i = 0; i < count; i++) LittleFS.remove(names[i]);
}

static void handleUploadChunk(AsyncWebServerRequest* request, String filename,
                              size_t index, uint8_t* data, size_t len, bool final)
{
    if (index == 0) {
        upOk = false;
        upSize = 0;
        upMarkPos = 0;
        upMarkLen = 0;
        upMarkFound = false;
        upFile = File();

        bool tokenOk = uiToken.length() > 0 &&
                       request->hasParam("token") &&
                       request->getParam("token")->value() == uiToken;

        upNode = nodeParam(request);
        if (!tokenOk || !upNode || otaJob.active) return;

        if (!LittleFS.exists(NODE_FW_DIR)) LittleFS.mkdir(NODE_FW_DIR);
        else clearOldImages();   // оновлення одне за раз: усі образи в /fw уже віддані

        char path[40];
        fwPath(path, sizeof(path), upNode, true);
        upFile = LittleFS.open(path, FILE_WRITE);
        if (!upFile) return;

        upMd5.begin();
    }

    if (!upFile) return;

    if (upFile.write(data, len) != len) {
        upFile.close();
        upFile = File();
        return;
    }

    upMd5.add(data, len);
    scanMarker(data, len);
    upSize += len;

    if (final) {
        upFile.close();
        upFile = File();
        upMd5.calculate();
        upMd5.getBytes(upMd5Raw);
        upMd5.getChars(upMd5Hex);
        upOk = true;
    }
}

static void handleUploadDone(AsyncWebServerRequest* request)
{
    if (!checkUiAuth(request)) return;

    uint8_t nodeId = nodeParam(request);
    char tmp[40];
    fwPath(tmp, sizeof(tmp), nodeId, true);

    if (otaJob.active)               { sendJsonError(request, 409, "Інше оновлення вже триває"); return; }
    if (!upOk || nodeId != upNode)   { LittleFS.remove(tmp); sendJsonError(request, 400, "Файл не прийнято"); return; }
    if (!upMarkFound)                { LittleFS.remove(tmp); sendJsonError(request, 400, "Це не прошивка вузла (немає маркера CLDLS-NODE)"); return; }

    NodeRecord rec = readNodeRecord(nodeId);

    String reason;
    if (!rec.found || !rec.lmkOk)    reason = "Вузол не знайдено";
    else if (rec.viaId != 0)         reason = "Вузол за ретранслятором — лише UART";
    else if (!rec.variant[0])        reason = "Спочатку опитайте вузол";
    else if (strcmp(rec.variant, upMarkName) != 0)
        reason = String("Прошивка ") + upMarkName + " не підходить вузлу " + rec.variant;
    else if (upSize > rec.freeKb * 1024UL)
        reason = "Прошивка не вміщується у flash вузла";

    if (reason.length()) {
        LittleFS.remove(tmp);
        sendJsonError(request, 409, reason.c_str());
        return;
    }

    char path[40];
    fwPath(path, sizeof(path), nodeId, false);
    if (!sdReplaceFile(tmp, path)) { sendJsonError(request, 500, "Помилка запису файлу"); return; }

    uint32_t token = esp_random() | 1;

    otaJob.active = false;
    otaJob.nodeId = nodeId;
    otaJob.token = token;
    otaJob.size = upSize;
    strlcpy(otaJob.md5, upMd5Hex, sizeof(otaJob.md5));
    otaJob.served = false;
    otaJob.servedTs = 0;
    otaJob.lastTx = 0;
    prepareOtaPacket(otaJob.pkt, nodeId, rec.lmk, token, upSize, upMd5Raw);
    otaJob.sendNow = true;
    otaJob.active = true;

    debugLog(LOG_ESPNOW, "Node OTA node=%u: %u bytes, md5=%s", nodeId, upSize, upMd5Hex);
    request->send(200, "application/json", "{\"status\":\"ok\"}");
}

// ===== API =====

void setupNodeOtaApi()
{
    // Завантаження прошивки вузла: multipart, ?node=<id>&token=<uiToken>
    server.on("/api/node/ota/upload", HTTP_POST, handleUploadDone, handleUploadChunk);

    // Опитати вузол (CMD_INFO): ?node=<id>&token=<uiToken>
    server.on("/api/node/info", HTTP_POST, [](AsyncWebServerRequest* request) {
        if (!checkUiAuth(request)) return;

        uint8_t nodeId = nodeParam(request);
        NodeRecord rec = readNodeRecord(nodeId);

        if (!rec.found || !rec.lmkOk) { sendJsonError(request, 404, "Вузол не знайдено"); return; }
        if (rec.viaId != 0)          { sendJsonError(request, 409, "Вузол за ретранслятором"); return; }

        infoJob.active = false;
        infoJob.nodeId = nodeId;
        infoJob.lastTx = 0;
        buildENCPacket(infoJob.pkt, rec.lmk, MSG_CMD, CMD_INFO, 0, nodeId);
        infoJob.sendNow = true;
        infoJob.active = true;

        request->send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Скасувати очікування (OTA та INFO)
    server.on("/api/node/ota/cancel", HTTP_POST, [](AsyncWebServerRequest* request) {
        if (!checkUiAuth(request)) return;

        otaJob.active = false;
        infoJob.active = false;
        request->send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Стан слотів: {"ota":{"node":5,"state":"waiting"|"downloading"}|null,"info":{"node":5}|null}
    server.on("/api/node/ota/status", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkUiAuth(request)) return;

        char buf[96];
        char ota[48] = "null";
        char info[24] = "null";

        if (otaJob.active)
            snprintf(ota, sizeof(ota), "{\"node\":%u,\"state\":\"%s\"}",
                     otaJob.nodeId, otaJob.served ? "downloading" : "waiting");
        if (infoJob.active)
            snprintf(info, sizeof(info), "{\"node\":%u}", infoJob.nodeId);

        snprintf(buf, sizeof(buf), "{\"ota\":%s,\"info\":%s}", ota, info);
        request->send(200, "application/json", buf);
    });

    // Віддача прошивки вузлу: ?t=<одноразовий токен>, лише раз на завдання
    server.on("/api/node/fw", HTTP_GET, [](AsyncWebServerRequest* request) {
        char expected[9];
        snprintf(expected, sizeof(expected), "%08lx", (unsigned long)otaJob.token);

        if (!otaJob.active || otaJob.served ||
            !request->hasParam("t") ||
            request->getParam("t")->value() != expected)
        {
            request->send(403, "text/plain", "BAD TOKEN");
            return;
        }

        uint8_t  nodeId = otaJob.nodeId;
        uint32_t size = otaJob.size;

        otaJob.servedTs = millis();
        otaJob.served = true;

        // Файл віддаємо шматками, кожен — під SdLock з коротким тайм-аутом.
        // Читати файли без замка паралельно з loop() не можна (BUG-12): у 1.1.34
        // це ламало читання інших файлів і закінчилось WDT_Task. Замок зайнятий —
        // RESPONSE_TRY_AGAIN, задача AsyncTCP не блокується.
        AsyncWebServerResponse* r = request->beginResponse(
            "application/octet-stream", size,
            [nodeId, size](uint8_t* buf, size_t maxLen, size_t index) -> size_t
            {
                if (index >= size) return 0;

                SdLock sdGuard(NODE_FW_LOCK_TIMEOUT);
                if (!sdGuard) return RESPONSE_TRY_AGAIN;

                char path[40];
                fwPath(path, sizeof(path), nodeId, false);

                File f = LittleFS.open(path, FILE_READ);
                if (!f) return 0;

                size_t want = size - index;
                if (want > maxLen) want = maxLen;
                if (want > NODE_FW_CHUNK) want = NODE_FW_CHUNK;

                size_t n = f.seek(index) ? f.read(buf, want) : 0;
                f.close();
                return n;
            });
        r->addHeader("x-MD5", otaJob.md5);
        request->send(r);

        debugLog(LOG_ESPNOW, "Node OTA node=%u: download", otaJob.nodeId);
    });
}
