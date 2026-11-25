// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <Arduino.h>
#include <ArduinoJson.h>

#include "io.h"
#include "provision.h"
#include "ds.h"
#include "bmsble.h"
#include "espnow_manager.h"
#include "core.h"

bool provisioningActive = false;
uint32_t provisioningEnd = 0;
int8_t provisionRssiLimit = -100;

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

    File out = SD.open("/devices_tmp.json", FILE_WRITE);
    if (!out) return;

    out.print("{\"devices\":[");
    bool first = true;
    bool changed = false;

    bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson){

        StaticJsonDocument<512> doc;
        if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

        if (strcmp(doc["interface"] | "", "ESP") == 0 &&
            (doc["nodeid"] | -1) == e.nodeId) {

            // 🔥 MAC перевірка (важливо!)
            if (strcmp(doc["addr"] | "", e.addr) == 0) {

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
    if (!changed) {
        SD.remove("/devices_tmp.json");
        return;
    }

    sdReplaceFile("/devices_tmp.json", "/devices.json", readOk);
    memoryStatusInvalidate();
}

void processCandidateQueue()
{
    static uint32_t lastWrite = 0;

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

    File out = SD.open("/provision_tmp.json", FILE_WRITE);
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

        StaticJsonDocument<1024> typeDoc;
        DeserializationError err = deserializeJson(typeDoc, objJson);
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
            uint8_t paramType = p["paramType"] | 0;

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

void ensureSystemDevices()
{
    SdLock sdGuard;
    if (!sdGuard) return;

    File out = SD.open("/devices.tmp", "w");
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
        SD.remove("/devices.tmp");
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
