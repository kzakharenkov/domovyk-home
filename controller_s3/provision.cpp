// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>

#include "io.h"
#include "provision.h"
#include "boardio.h"
#include "ds.h"
#include "bmsble.h"
#include "espnow_manager.h"
#include "core.h"

bool provisioningActive = false;
uint32_t provisioningEnd = 0;
int8_t provisionRssiLimit = -100;
uint8_t  lastRekeyNode = 0;   // вузол, якому щойно оновили ключ (майстер: «ключ оновлено»)
uint32_t lastRekeyMs = 0;

SimpleQueue<CandidateEvent, 5> candidateQueue;
bool isProvisioned(const char* id)
{
    bool found = false;

    // лише id: запис REST-пристрою з багатьма параметрами не вміщається в 512 Б
    StaticJsonDocument<32> filter;
    filter["id"] = true;

    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson){

            StaticJsonDocument<128> doc;
            if (deserializeJson(doc, objJson, DeserializationOption::Filter(filter))) return;

            const char* existingId = doc["id"];
            if (!existingId) return;

            if (strcmp(existingId, id) == 0) {
                found = true;
            }
        });

    return found;
}

// Function for device provision
void serializeCandidate(File& out, JsonObject obj, bool &first)
{
    if (!first) out.print(",");
    first = false;

    serializeJson(obj, out);
}

void startProvisioning(uint32_t durationMs = PROVISION_WINDOW) {
    provisioningActive = true;
    provisioningEnd = millis() + durationMs;
}

void stopProvisioning() {
    provisioningActive = false;
    provisioningEnd = 0;
    debugLog(LOG_PROVISION, "Provisioning stopped by user");
}

void updateProvisioning() {
    if (provisioningActive && millis() > provisioningEnd) {
        provisioningActive = false;
        debugLog(LOG_PROVISION, "Provisioning ended");
    }
}

bool isProvisioningActive() {
    return provisioningActive;
}



void tryUpdateLmk(const CandidateEvent& e)
{
    SdLock sdGuard;
    if (!sdGuard) return;

    File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
    if (!out) return;

    out.print("{\"devices\":[");
    bool first = true;
    bool changed = false;
    bool matched = false;   // вузол із цим nodeId і MAC є в devices.json

    bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson){

        // 1536, а не 512: запис вузла (~300–410 Б тексту, 15 полів, params/controls) після розбору займає
        // ~700–800 Б — у 512 deserializeJson давав NoMemory, запис копіювався як є, і ротація ключа не
        // спрацьовувала ні для одного вузла (2026-12-06, «Котик 2»)
        StaticJsonDocument<1536> doc;
        DeserializationError err = deserializeJson(doc, objJson);
        if (err) {
            if (objJson.indexOf("\"ESP\"") >= 0)
                debugLog(LOG_ESPNOW, "rekey: запис вузла не розібрано (%s, %u Б)", err.c_str(), objJson.length());
            sdCopyRawObject(out, objJson, first);
            return;
        }

        if (strcmp(doc["interface"] | "", "ESP") == 0 &&
            (doc["nodeid"] | -1) == e.nodeId) {

            // 🔥 MAC перевірка (важливо!)
            if (strcmp(doc["addr"] | "", e.addr) == 0) {

                matched = true;
                char lmkStr[33];
                bytesToHex(e.lmk, 16, lmkStr);

                // 🔥 оновлюємо тільки якщо змінився
                if (strcmp(doc["lmk"] | "", lmkStr) != 0) {

                    doc["lmk"] = lmkStr;
                    changed = true;

                    debugLog(LOG_PROVISION,
                        "Updated LMK nodeId=%d RSSI=%d",
                        e.nodeId,
                        e.rssi);
                }
            }
        }

        if (!first) out.print(",");
        first = false;
        serializeJson(doc, out);
    });

    out.print("]}");
    out.close();

    // LMK не змінився — devices.json не чіпаємо
    bool saved = !changed;
    if (!changed) {
        LittleFS.remove("/devices_tmp.json");
    } else {
        saved = sdReplaceFile("/devices_tmp.json", "/devices.json", readOk);
        memoryStatusInvalidate();
    }

    // Ротація ключа: вузол переходить на новий ключ, лише отримавши пакет контролера цим ключем.
    // Датчик подій після провізії одразу засинає — тож підтвердження шлемо зараз, поки кнопку тримають
    // (на кожен HELLO, і коли ключ уже збережено). Раніше вузол лишався на старому ключі, контролер — на
    // новому: «Encryption error» (2026-12-06, «Котик 2»)
    if (saved && matched) {
        espnowConfirmRekey(e.nodeId, e.mac, e.lmk);
        lastRekeyNode = e.nodeId;
        lastRekeyMs = millis();
    }
}

// Новий вузол щойно додано (/api/provision/add, задача AsyncTCP): підтвердження ключа шле loop
// (seqCounter, pollingPeer — лише з loop task)
static volatile bool espConfirmPending = false;
static uint8_t espConfirmNode = 0;
static uint8_t espConfirmMac[6];
static uint8_t espConfirmLmk[16];

void requestEspConfirm(uint8_t nodeId, const uint8_t* mac, const uint8_t* lmk)
{
    memcpy(espConfirmMac, mac, 6);
    memcpy(espConfirmLmk, lmk, 16);
    espConfirmNode = nodeId;
    espConfirmPending = true;
}

void processCandidateQueue()
{
    static uint32_t lastWrite = 0;

    // Вузол, що вже мав ключ (від іншого контролера чи попередньої провізії), переходить на новий лише
    // отримавши пакет контролера ним. Раніше після «Додати» контролер мовчав — датчик засинав на старому
    // ключі, і нові дані не розшифровувались (2026-12-08, «Датчик двері» на тестовому)
    if (espConfirmPending) {
        espConfirmPending = false;
        espnowConfirmRekey(espConfirmNode, espConfirmMac, espConfirmLmk);
    }

    updateProvisioning();
    scanDsSensors();

    if (millis() - lastWrite < 3000) return;
    lastWrite = millis();

    // BLE-скан — і коли черга порожня: раніше він стартував лише з чергою, а
    // по завершенню провізії не зупинявся (гілка stop була недосяжна)
    scanBleDevices();

    if (candidateQueue.isEmpty()) return;

    #define MAX_BATCH 10

    CandidateEvent batch[MAX_BATCH];
    uint8_t count = 0;

    CandidateEvent e;

    // ===== 1. ЗБІР (обмежений!) =====
    while (count < MAX_BATCH && candidateQueue.pop(e)) {

        char id[32];
        buildId(e, id);

        // ===== вже provisioned =====
        if (isProvisioned(id)) {

            // 🔥 REKEY тільки для ESP
            if (strcmp(e.interface, "ESP") == 0 && isProvisioningActive()) {
                tryUpdateLmk(e);
            }

            continue;
        }

        // ===== локальний dedupe =====
        bool dup = false;

        for (int i = 0; i < count; i++) {
            char tmp[32];
            buildId(batch[i], tmp);

            if (strcmp(tmp, id) == 0) {
                dup = true;
                break;
            }
        }

        if (dup) continue;

        // ===== перевірка в файлі (дорога, але 1 раз) =====
        if (candidateExists(id)) continue;

        batch[count++] = e;
    }

    if (count == 0) return;

    // ===== 2. ЗАПИС =====

    SdLock sdGuard;
    if (!sdGuard) return;

    File out = LittleFS.open("/provision_tmp.json", FILE_WRITE);
    if (!out) return;

    out.print("{\"candidates\":[");

    bool first = true;

    // 📥 старі кандидати
    bool readOk = parseJsonArrayFromFile("/provision.json", "candidates",
        [&](const String& objJson){

            StaticJsonDocument<512> doc;
            if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

            serializeCandidate(out, doc.as<JsonObject>(), first);
        });

    // ===== 3. НОВІ =====

    for (int i = 0; i < count; i++) {

        StaticJsonDocument<512> doc;
        JsonObject obj = doc.to<JsonObject>();

        char id[32];
        buildId(batch[i], id);

        obj["id"] = id;
        obj["interface"] = batch[i].interface;
        obj["addr"] = batch[i].addr;
        obj["devicetype"] = batch[i].devicetype;

        if (strcmp(batch[i].interface, "BLE") == 0) {
          obj["name"] = (char*)batch[i].lmk;
        }

        if (strcmp(batch[i].interface, "ESP") == 0) {

            obj["nodeId"] = batch[i].nodeId;
            obj["rssi"] = batch[i].rssi;
            obj["version"] = batch[i].version;

            char lmkStr[33];
            bytesToHex(batch[i].lmk, 16, lmkStr);
            obj["lmk"] = lmkStr;
        }

        serializeCandidate(out, obj, first);
    }

    out.print("]}");
    out.close();

    sdReplaceFile("/provision_tmp.json", "/provision.json", readOk);
}


void enqueueKwsCandidate(uint8_t addr)
{
    CandidateEvent e = {};

    strcpy(e.interface, "RS485");
    sprintf(e.addr, "%d", addr);
    e.devicetype = 2;

    candidateQueue.push(e);
}


void enqueueBleCandidate(const uint8_t *mac,
                         const char* name,
                         uint8_t device_type,
                         int rssi)
{
    if (rssi < provisionRssiLimit) return;

    CandidateEvent e = {};

    strncpy(e.interface, "BLE", sizeof(e.interface) - 1);
    sprintf(e.addr, "%02X:%02X:%02X:%02X:%02X:%02X",
        mac[0], mac[1], mac[2],
        mac[3], mac[4], mac[5]);
    
    strncpy((char*)e.lmk, name, 15);
    e.lmk[15] = '\0';
   

    e.rssi = rssi;
    e.devicetype = device_type;



    candidateQueue.push(e);
}
void enqueueEspCandidate(const uint8_t *mac, const uint8_t *lmk,
                         uint8_t nodeId, uint8_t device_type,
                         uint8_t version, int8_t rssi)
{
    CandidateEvent e = {};
	
	  if (rssi < provisionRssiLimit) {
        return; // сигнал занадто сильний
    }
    

    strcpy(e.interface, "ESP");

    memcpy(e.mac, mac, 6);
    memcpy(e.lmk, lmk, 16);

    e.nodeId = nodeId;
    e.rssi = rssi;
    e.devicetype = device_type;
    e.version = version;

    // addr як MAC string
    sprintf(e.addr, "%02X:%02X:%02X:%02X:%02X:%02X",
        mac[0], mac[1], mac[2],
        mac[3], mac[4], mac[5]);

    candidateQueue.push(e);
}
// Зовнішній пристрій надіслав пакет на /api/data?addr=… з невідомою адресою
void enqueueRestCandidate(const char* addr)
{
    CandidateEvent e = {};

    strcpy(e.interface, "REST");
    strncpy(e.addr, addr, sizeof(e.addr) - 1);
    e.devicetype = REST_GENERIC_TYPE;

    candidateQueue.push(e);
}

void enqueueDsCandidate(const char* addr)
{
    CandidateEvent e = {};

    strcpy(e.interface, "DS");
    strncpy(e.addr, addr, sizeof(e.addr)-1);
    e.devicetype = 1;

    candidateQueue.push(e);
}

void buildId(const CandidateEvent& e, char* out)
{
    if (strcmp(e.interface, "ESP") == 0) {
        sprintf(out, "esp_%d", e.nodeId);
    }
    else if (strcmp(e.interface, "DS") == 0) {
        sprintf(out, "ds_%s", e.addr);
    }
    else if (strcmp(e.interface, "RS485") == 0) {
        sprintf(out, "kws_%s", e.addr);
    }
     else if (strcmp(e.interface, "BLE") == 0) {
        sprintf(out, "ble_%s", e.addr);
    }
    else if (strcmp(e.interface, "REST") == 0) {
        sprintf(out, "rest_%s", e.addr);
    }
}
//Function for device provision
bool candidateExists(const char* id)
{
    bool found = false;

    parseJsonArrayFromFile("/provision.json", "candidates",
        [&](const String& objJson){

            StaticJsonDocument<512> doc;
            if (deserializeJson(doc, objJson)) return;

            const char* existingId = doc["id"];
            
            if (existingId && strcmp(existingId, id) == 0) {
                found = true;
            }
        });

    return found;
}

void buildParamsFromType(JsonObject dev, int devicetype, uint32_t deviceKey)
{
    parseJsonArrayFromFile("/device_types.json", "device_types",
    [&](const String& objJson){

        // лише id та імена: у ключниці (тип 5) десять параметрів — повний опис у 1 КБ на межі
        StaticJsonDocument<96> filter;
        filter["id"] = true;
        filter["params"][0]["name"] = true;
        filter["controls"][0]["name"] = true;

        StaticJsonDocument<1024> typeDoc;
        DeserializationError err = deserializeJson(typeDoc, objJson, DeserializationOption::Filter(filter));
        if (err)
        {
            debugLog(LOG_PROVISION, "Json error: %s", err.c_str());
            return;
        }

        if ((typeDoc["id"] | -1) != devicetype) return;

        JsonArray paramsDef = typeDoc["params"];
        if (!paramsDef) return;

        JsonObject params = dev.createNestedObject("params");

        for (JsonObject p : paramsDef) {

            String nameStr = p["name"] | "";

            if (nameStr.length() == 0) {
                debugLog(LOG_PROVISION, "Empty param name");
                continue;
            }

            uint32_t key = makeKey(deviceKey, nameStr.c_str());

            params[nameStr] = key;
        }

        JsonArray contrDef = typeDoc["controls"];
        if (!contrDef) return;

        JsonObject controls = dev.createNestedObject("controls");

        for (JsonObject p : contrDef) {

            String nameStr = p["name"] | "";
           

            if (nameStr.length() == 0) {
                debugLog(LOG_PROVISION, "Empty param name");
                continue;
            }

            uint32_t key = makeKey(deviceKey, nameStr.c_str());

            controls[nameStr] = key;
        }
    });
}

struct BoardioAddCtx { JsonObject have; uint32_t devkey; const char* id; bool changed; };

static void boardioAdd(const char* name, void* p)
{
    BoardioAddCtx* c = (BoardioAddCtx*)p;
    if (c->have.containsKey(name)) return;
    c->have[String(name)] = makeKey(c->devkey, name);
    c->changed = true;
    debugLog(LOG_PROVISION, "[SYSTEM] %s: додано %s (вивід плати)", c->id, name);
}

// Системний пристрій плати (GPIO) зі старішого devices.json: дописати параметри й керування, які з'явились
// у його типі пізніше (2.0: входи L2/L3 і реле плати controller-s3). Ключі — ті самі makeKey, що й
// при створенні. Інші системні (REST_100) не чіпаємо: їхній набір користувач міняє сам.
static bool completeSystemDevice(JsonDocument& devDoc)
{
    if (!(devDoc["system"] | false) || strcmp(devDoc["interface"] | "", "GPIO") != 0) return false;

    int typeId = devDoc["devicetype"] | -1;
    uint32_t devkey = devDoc["devkey"].as<uint32_t>();   // «| 0» дав би 0: ключ більший за int
    if (typeId < 0 || !devkey) return false;

    bool changed = false;
    parseJsonArrayFromFile("/device_types.json", "device_types",
        [&](const String& objJson)
        {
            StaticJsonDocument<2048> type;
            if (deserializeJson(type, objJson) || (type["id"] | -2) != typeId) return;

            // Колишня назва типу — нова (2.3.0: на пристрої тепер і виводи J5/J6)
            if (!strcmp(devDoc["name"] | "", "Mains monitor")) {
                devDoc["name"] = "Плата контролера";
                changed = true;
            }
            const char* groups[] = { "params", "controls" };
            for (const char* g : groups) {
                bool isCtl = !strcmp(g, "controls");
                JsonObject have = devDoc[g].isNull() ? devDoc.createNestedObject(g) : devDoc[g].as<JsonObject>();
                JsonArray want = type[g].as<JsonArray>();
                for (JsonObject p : want) {
                    const char* name = p["name"] | "";
                    if (!name[0] || have.containsKey(name)) continue;
                    // Ключ — копією (String): const char* ArduinoJson зберігає вказівником, а документ типу
                    // зникає після цього виклику — у devices.json потрапляло сміття («ype» замість l2_state)
                    have[String(name)] = makeKey(devkey, name);
                    changed = true;
                    debugLog(LOG_PROVISION, "[SYSTEM] %s: додано %s", devDoc["id"] | "?", name);
                }
                // Виводи J5/J6 за /gpio_map.json (boardio.cpp): вхід / аналоговий — параметр, вихід — керування
                BoardioAddCtx ctx { have, devkey, devDoc["id"] | "?", false };
                boardioForEach(isCtl, boardioAdd, &ctx);
                if (ctx.changed) changed = true;
                // Набір системного GPIO задає тип: зайве (зокрема те сміття) — геть разом зі слотом кешу
                String extra[12];
                uint8_t nExtra = 0;
                for (JsonPair kv : have) {
                    bool known = boardioWants(kv.key().c_str(), isCtl);
                    for (JsonObject p : want)
                        if (!strcmp(p["name"] | "", kv.key().c_str())) { known = true; break; }
                    if (!known && nExtra < 12) extra[nExtra++] = kv.key().c_str();
                }
                for (uint8_t i = 0; i < nExtra; i++) {
                    if (!strcmp(g, "params")) clearValue(have[extra[i]].as<uint32_t>());
                    have.remove(extra[i]);
                    changed = true;
                    debugLog(LOG_PROVISION, "[SYSTEM] %s: прибрано %s", devDoc["id"] | "?", extra[i].c_str());
                }
            }
        });
    if (changed && devDoc.overflowed()) return false;
    return changed;
}

void ensureSystemDevices()
{
    SdLock sdGuard;
    if (!sdGuard) return;

    File out = LittleFS.open("/devices.tmp", "w");
    if (!out) return;

    out.print("{\"devices\":[");

    bool first = true;
    bool added = false;

    // ===== 1. КОПІЮЄМО ІСНУЮЧІ =====
    bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            StaticJsonDocument<2048> dev;
            if (deserializeJson(dev, objJson)) { sdCopyRawObject(out, objJson, first); return; }

            if (completeSystemDevice(dev)) added = true;

            if (!first) out.print(",");
            serializeJson(dev, out);
            first = false;
        });

    // ===== 2. ДОДАЄМО SYSTEM DEVICES =====
    parseJsonArrayFromFile("/device_types.json", "device_types",
        [&](const String& objJson)
        {
            StaticJsonDocument<2048> type;
            if (deserializeJson(type, objJson)) return;

            if (!(type["system"] | false)) return;

            int typeId = type["id"] | -1;

            // 🔥 якщо вже є — пропускаємо
            if (isDeviceTypeProvisioned(typeId)) return;

            StaticJsonDocument<2048> dev;

            buildDeviceFromType(dev, type);

            if (!first) out.print(",");
            serializeJson(dev, out);
            first = false;
            added = true;

            debugLog(LOG_PROVISION, "[SYSTEM] added type=%d", typeId);
        });

    out.print("]}");
    out.close();

    // нічого не додано — devices.json не переписуємо при кожному старті
    if (!added) {
        LittleFS.remove("/devices.tmp");
        return;
    }

    sdReplaceFile("/devices.tmp", "/devices.json", readOk);
    memoryStatusInvalidate();
}

bool isDeviceTypeProvisioned(int typeId)
{
    bool found = false;

    // лише devicetype: запис, що не вмістився б у документ, давав «немає» —
    // і системний пристрій (REST_100) додавався б повторно при кожному старті
    StaticJsonDocument<32> filter;
    filter["devicetype"] = true;

    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            StaticJsonDocument<64> doc;
            if (deserializeJson(doc, objJson, DeserializationOption::Filter(filter))) return;

            if ((doc["devicetype"] | -1) == typeId)
            {
                found = true;
            }
        });

    return found;
}

void buildDeviceFromType(JsonDocument& devDoc, JsonDocument& typeDoc)
{
    JsonObject dev = devDoc.to<JsonObject>();
    JsonObject type = typeDoc.as<JsonObject>();

    const char* interface = type["interface"] | "";
    int devicetype = type["id"] | 0;

    // ===== БАЗОВІ ПОЛЯ =====
    dev["devicetype"] = devicetype;
    dev["interface"] = interface;
    dev["system"] = true;
    //dev["application"] = 0;

    // id/name
    String id = String(interface) + "_" + String(devicetype);
    dev["id"] = id;
    dev["name"] = type["type"] | id;

    // addr (мінімальний стабільний)
    dev["addr"] = "1";

    // ===== DEVKEY =====
    uint32_t devkey = makeDataKey(interface, "1");
    dev["devkey"] = devkey;

    // ===== PARAMS =====
    JsonObject params = dev.createNestedObject("params");

    JsonArray pArr = type["params"];
    for (JsonObject p : pArr)
    {
        const char* pname = p["name"] | "";
        if (!pname || !pname[0]) continue;

        uint32_t key = makeKey(devkey, pname);
        params[pname] = key;

        debugLog(LOG_PROVISION, "[PARAM] %s.%s = %u", id.c_str(), pname, key);
    }

    JsonObject controls = dev.createNestedObject("controls");

    JsonArray cArr = type["controls"];
    for (JsonObject p : cArr)
    {
        const char* cname = p["name"] | "";
        if (!cname || !cname[0]) continue;

        uint32_t key = makeKey(devkey, cname);
        controls[cname] = key;

        debugLog(LOG_PROVISION, "[controls] %s.%s = %u", id.c_str(), cname, key);
    }
}
