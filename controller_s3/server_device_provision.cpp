// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"
#include "battmon.h"
#include "labels.h"

extern AsyncWebServer server;
extern uint32_t provisioningEnd;
extern int8_t provisionRssiLimit;

void setupProvisionListApi()
{
  // Файл віддаємо потоком, як є: раніше — StaticJsonDocument<4096> на стеку
  // async_tcp і вся відповідь у heap; сторінка провізії опитує це щокілька секунд
  server.on("/api/provision/list", HTTP_GET,
    [](AsyncWebServerRequest *request)
  {
    if (!sendSdFile(request, "/provision.json", "application/json"))   // черга — web_static.cpp
      request->send(200, "application/json", "{\"candidates\":[]}");
  });

server.on("/api/provision/scan", HTTP_GET, [](AsyncWebServerRequest *request) {
	bool kwsfound=false;
	uint8_t addr = 0;
	startProvisioning(PROVISION_WINDOW);

    // rsall=1 — перебір усіх адрес 1–247 у циклі (майстер «Додати пристрій»), стан — у /api/provision/status
    if (request->hasParam("rsall") && request->getParam("rsall")->value() == "1") kwsScanAllStart();

    if (request->hasParam("addr")) {
		addr = request->getParam("addr")->value().toInt(); 
	     if ((addr != 0) &&(addr < 247)) {
		
		kwsfound = scanKwsCandidates(addr);
		
	
		}
    }
	
	 provisionRssiLimit = -100;

    if (request->hasParam("rssi")) {
        provisionRssiLimit = request->getParam("rssi")->value().toInt();
    }
    
    String resp = "{";
    resp += "\"addr\":" + String(addr) + ",";
    resp += "\"kwsfound\":" + String(kwsfound ? "true" : "false") + ",";
    resp += "\"provisioning\":true";
    resp += "}";

    request->send(200, "application/json", resp);
});

server.on("/api/provision/stop", HTTP_POST, [](AsyncWebServerRequest *request) {

    stopProvisioning();

    request->send(200, "application/json", "{\"status\":\"stopped\"}");
});

server.on("/api/provision/status", HTTP_GET, [](AsyncWebServerRequest *request) {

    uint32_t now = millis();

    uint32_t remaining = 0;
    uint32_t total = 0;

    if (isProvisioningActive()) {
        if (provisioningEnd > now) {
            remaining = provisioningEnd - now;
        } else {
            remaining = 0;
        }

        total = PROVISION_WINDOW;
    }

    uint8_t progress = 0;

    if (total > 0) {
        progress = 100 - ((remaining * 100) / total);
    }

    String resp = "{";
    resp += "\"active\":" + String(isProvisioningActive() ? "true" : "false") + ",";
    resp += "\"remaining\":" + String(remaining) + ",";
    resp += "\"progress\":" + String(progress) + ",";
    // перебір адрес RS-485 (rsall): чи йде, скільки перевірено з 247, скільки знайдено
    resp += "\"rsAll\":" + String(kwsScanActive() ? "true" : "false") + ",";
    resp += "\"rsChecked\":" + String(kwsScanCheckedCount()) + ",";
    resp += "\"rsFound\":" + String(kwsScanFoundCount()) + ",";
    // ротація ключа вже доданого вузла (кандидата для нього немає): хто й скільки мс тому — майстер
    // показує «ключ оновлено»
    resp += "\"rekeyNode\":" + String(lastRekeyNode) + ",";
    resp += "\"rekeyAgo\":" + String(lastRekeyNode ? now - lastRekeyMs : 0);
    resp += "}";

    request->send(200, "application/json", resp);
});

}
// ===================== SETUP API =====================
void SetupDeviceAPI() {

    // devices.json і є {"devices":[...]} — віддаємо потоком. Раніше файл розбирався
    // по байту (~0,6 с у async_tcp) і вся відповідь лежала в heap
    server.on("/api/devices/list", HTTP_GET, [](AsyncWebServerRequest *request){

        if (!sendSdFile(request, "/devices.json", "application/json"))
            request->send(200, "application/json", "{\"devices\":[]}");
    });

    // якість зв'язку бездротових пристроїв (ESP-NOW, BLE) — з ОЗП, див. linkstat.h
    server.on("/api/link/stats", HTTP_GET, [](AsyncWebServerRequest *request){

        static size_t sizeHint = 1024;

        sendJsonStream(request, sizeHint, [](Print& out) { writeLinkStatsJson(out); });
    });
}
void SetupDeviceSaveAPI()
{
    server.on(
        "/api/device/save",
        HTTP_POST,
        [](AsyncWebServerRequest *request){},
        NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
        {
            StaticJsonDocument<2048> body;

            if (deserializeJson(body, data, len)) {
                request->send(400, "application/json", "{\"error\":\"bad json\"}");
                return;
            }

            const char* id = body["id"];
            if (!id) {
                request->send(400, "application/json", "{\"error\":\"id required\"}");
                return;
            }

            if (strlen(body["token"] | "") >= REST_TOKEN_LEN) {
                request->send(400, "application/json", "{\"error\":\"Токен — до 32 символів\"}");
                return;
            }

            SdLock sdGuard;
            if (!sdGuard) {
                request->send(503, "application/json", "{\"error\":\"sd busy\"}");
                return;
            }

            File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
            if (!out) {
                request->send(500, "application/json", "{\"error\":\"write fail\"}");
                return;
            }

            out.print("{\"devices\":[");

            bool first = true;
            bool updated = false;

            // назви параметрів (labels.h): ім'я параметра → ключ — з запису пристрою
            uint32_t lblKeys[8];
            const char* lblNames[8];
            uint8_t lblN = 0;
            JsonObject lblBody = body["labels"];

            bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
            [&](const String& objJson){

                StaticJsonDocument<2048> doc;
                if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

                const char* curId = doc["id"];

                if (curId && strcmp(curId, id) == 0) {

                    // 🔥 оновлення полів
                    if (body.containsKey("name"))
                        doc["name"] = body["name"];

                    if (body.containsKey("devicetype"))
                        doc["devicetype"] = body["devicetype"];

                    if (body.containsKey("application"))
                        doc["application"] = body["application"];

                    if (body.containsKey("pollInterval"))
                        doc["pollInterval"] = body["pollInterval"];

                    if (body.containsKey("viaId"))
                        doc["viaId"] = body["viaId"];

                    // BLE-мітка: хвилин без пакетів, перш ніж вважати її відсутньою
                    if (body.containsKey("absentMin"))
                    {
                        uint32_t m = body["absentMin"] | 0u;
                        if (m) doc["absentMin"] = m;
                        else doc.remove("absentMin");
                    }

                    // батарея датчика (1.1.98): поріг заміни, В (0 — не стежити) і тип батарей для сторінки
                    if (body.containsKey("battThr"))
                    {
                        float t = body["battThr"] | 0.0f;
                        if (t > 0) doc["battThr"] = t;
                        else doc.remove("battThr");
                    }
                    if (body.containsKey("battChem"))
                    {
                        const char* c = body["battChem"] | "";
                        if (*c) doc["battChem"] = c;
                        else doc.remove("battChem");
                    }

                    // ключниця (2.1.0): слоти, які вузол має забути на наступному пробудженні (біти 0–7).
                    // Додаємо до тих, що вже чекають; знімає позначку espnow_manager, коли слот звільнився
                    if (body.containsKey("keyFree"))
                    {
                        uint8_t f = ((doc["keyFree"] | 0u) | (body["keyFree"] | 0u)) & 0xFF;
                        if (f) doc["keyFree"] = f;
                        else doc.remove("keyFree");
                    }

                    if (!lblBody.isNull())
                        for (JsonPair kv : lblBody)
                        {
                            uint32_t k = doc["params"][kv.key().c_str()] | 0u;
                            if (!k || lblN >= 8) continue;
                            lblKeys[lblN] = k;
                            lblNames[lblN] = kv.value() | "";
                            lblN++;
                        }

                    // REST-пристрій: токен, з яким він шле пакети (порожній — без перевірки)
                    if (body.containsKey("token"))
                    {
                        const char* t = body["token"] | "";
                        if (*t) doc["token"] = t;
                        else doc.remove("token");
                    }

                    updated = true;
                }

                if (!first) out.print(",");
                first = false;

                serializeJson(doc, out);
            });

            out.print("]}");
            out.close();

            if (!updated) {
                LittleFS.remove("/devices_tmp.json");
                request->send(404, "application/json", "{\"error\":\"not found\"}");
                return;
            }

            if (!sdReplaceFile("/devices_tmp.json", "/devices.json", readOk)) {
                request->send(500, "application/json", "{\"error\":\"save fail\"}");
                return;
            }
            memoryStatusInvalidate();
            battMonInvalidate();
            restConfigInvalidate();

            if (lblN && !labelsSet(lblKeys, lblNames, lblN)) {
                request->send(507, "application/json", "{\"error\":\"Назви не збережено: місця немає\"}");
                return;
            }

            request->send(200, "application/json", "{\"status\":\"saved\"}");
        }
    );
}
void SetupProvisionAddAPI()
{
    server.on(
        "/api/provision/add",
        HTTP_POST,
        [](AsyncWebServerRequest *request){},
        NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
        {
            StaticJsonDocument<128> body;

            DeserializationError err = deserializeJson(body, data, len);
            if (err) {
                request->send(400, "application/json", "{\"error\":\"bad json\"}");
                return;
            }

            const char* id = body["id"];
            if (!id) {
                request->send(400, "application/json", "{\"error\":\"id required\"}");
                return;
            }

            // ===== знайти кандидата =====
            StaticJsonDocument<512> candidate;
            bool found = false;

            parseJsonArrayFromFile("/provision.json", "candidates",
            [&](const String& objJson){

                StaticJsonDocument<512> doc;
                if (deserializeJson(doc, objJson)) return;

                if (strcmp(doc["id"] | "", id) == 0) {
                    candidate.set(doc);
                    found = true;
                }
            });

            if (!found) {
                request->send(404, "application/json", "{\"error\":\"candidate not found\"}");
                return;
            }

            if (isProvisioned(id)) {
                request->send(409, "application/json", "{\"error\":\"already exists\"}");
                return;
            }

            // ===== створення device =====
            StaticJsonDocument<1024> dev;

            const char* interface = candidate["interface"];
            const char* addr = candidate["addr"];
            int devicetype=candidate["devicetype"]| 0;
            uint32_t devkey = makeDataKey(interface, addr);
      
            buildParamsFromType(dev.to<JsonObject>(), devicetype, devkey);

            // ===== вільні слоти кешу значень =====
            uint16_t need = dev["params"].as<JsonObject>().size();
            uint16_t reserved = cacheSlotsReserved();
            uint16_t freeSlots = reserved < MAX_VALUES ? MAX_VALUES - reserved : 0;

            if (need > freeSlots) {
                char msg[160];
                snprintf(msg, sizeof(msg),
                    "{\"error\":\"Немає вільних слотів: потрібно %u, вільно %u. Видаліть непотрібний пристрій\"}",
                    need, freeSlots);
                debugLog(LOG_PROVISION, "Додавання %s відхилено: потрібно %u слотів, вільно %u",
                         id, need, freeSlots);
                request->send(507, "application/json", msg);
                return;
            }
            
            dev["devkey"] = devkey;
            dev["id"] = id;
            dev["interface"] = interface;
            dev["devicetype"] = devicetype;
            dev["name"] = id;
            dev["application"] = 0;

            if (strcmp(interface, "ESP") == 0) {
                const char * lmk = candidate["lmk"];
                dev["addr"] = candidate["addr"];
                dev["nodeid"] = candidate["nodeId"] | 0;
                // ключниця без подій прокидається раз на ~1 год (таймер U1): значення застаріє за 3 × pollInterval
                dev["pollInterval"] = devicetype == DEVTYPE_KEY_HOLDER ? 3600000 : 300000;
                dev["viaId"] = 0;
                dev["lmk"] = lmk;

                // підтвердження нового ключа вузлу — одразу, поки кнопку провізії ще тримають (шле loop)
                uint8_t mac[6], key[16];
                if (parseMac(candidate["addr"] | "", mac) && hexToBytes(lmk, key, 16))
                    requestEspConfirm(candidate["nodeId"] | 0, mac, key);
            }
            else if (strcmp(interface, "DS") == 0) {
                dev["addr"] = candidate["addr"];
            }
            else if (strcmp(interface, "RS485") == 0) {
                dev["addr"] = candidate["addr"];
            }
            else if (strcmp(interface, "BLE") == 0) {
                dev["addr"] = candidate["addr"];
            }
            else if (strcmp(interface, "REST") == 0) {
                // параметри обирає користувач на rest.html — з типу їх немає
                dev["addr"] = candidate["addr"];
                dev["pollInterval"] = 30000;
            }

            // ===== запис =====
            SdLock sdGuard;
            if (!sdGuard) {
                request->send(503, "application/json", "{\"error\":\"sd busy\"}");
                return;
            }

            File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
            if (!out) {
                request->send(500, "application/json", "{\"error\":\"write fail\"}");
                return;
            }

            out.print("{\"devices\":[");
            bool first = true;

            bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
            [&](const String& objJson){

                StaticJsonDocument<1024> doc;
                if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

                if (!first) out.print(",");
                first = false;
                serializeJson(doc, out);
            });

            if (!first) out.print(",");
            serializeJson(dev, out);

            out.print("]}");
            out.close();

            if (!sdReplaceFile("/devices_tmp.json", "/devices.json", readOk)) {
                request->send(500, "application/json", "{\"error\":\"save fail\"}");
                return;
            }
            memoryStatusInvalidate();
            battMonInvalidate();
            restConfigInvalidate();

            request->send(200, "application/json", "{\"status\":\"added\"}");
        }
    );
}
void SetupProvisionDeleteAPI()
{
    server.on(
        "/api/provision/delete",
        HTTP_POST,
        [](AsyncWebServerRequest *request){},
        NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
        {
            StaticJsonDocument<128> body;

            if (deserializeJson(body, data, len)) {
                request->send(400, "application/json", "{\"error\":\"bad json\"}");
                return;
            }

            const char* id = body["id"];
            if (!id) {
                request->send(400, "application/json", "{\"error\":\"id required\"}");
                return;
            }

            SdLock sdGuard;
            if (!sdGuard) {
                request->send(503, "application/json", "{\"error\":\"sd busy\"}");
                return;
            }

            File out = LittleFS.open("/provision_tmp.json", FILE_WRITE);
            if (!out) {
                request->send(500, "application/json", "{\"error\":\"write fail\"}");
                return;
            }

            out.print("{\"candidates\":[");

            bool first = true;
            bool removed = false;

            bool readOk = parseJsonArrayFromFile("/provision.json", "candidates",
            [&](const String& objJson){

                StaticJsonDocument<384> doc;
                if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

                const char* curId = doc["id"];

                if (curId && strcmp(curId, id) == 0) {
                    removed = true;
                    return; // ❌ skip
                }

                if (!first) out.print(",");
                first = false;

                serializeJson(doc, out);
            });

            out.print("]}");
            out.close();

            if (!sdReplaceFile("/provision_tmp.json", "/provision.json", readOk)) {
                request->send(500, "application/json", "{\"error\":\"save fail\"}");
                return;
            }

            if (!removed) {
                request->send(404, "application/json", "{\"error\":\"not found\"}");
                return;
            }

            request->send(200, "application/json", "{\"status\":\"deleted\"}");
        }
    );
}
void SetupDeviceDeleteAPI()
{
    server.on(
        "/api/devices/delete",
        HTTP_POST,
        [](AsyncWebServerRequest *request){},
        NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
        {
            StaticJsonDocument<128> body;

            if (deserializeJson(body, data, len)) {
                request->send(400, "application/json", "{\"error\":\"bad json\"}");
                return;
            }

            const char* id = body["id"];
            if (!id) {
                request->send(400, "application/json", "{\"error\":\"id required\"}");
                return;
            }

            SdLock sdGuard;
            if (!sdGuard) {
                request->send(503, "application/json", "{\"error\":\"sd busy\"}");
                return;
            }

            File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
            if (!out) {
                request->send(500, "application/json", "{\"error\":\"write fail\"}");
                return;
            }

            out.print("{\"devices\":[");

            bool first = true;
            bool removed = false;
            uint32_t delKeys[16];   // параметри видаленого пристрою — прибрати їхні назви
            uint8_t delN = 0;

            bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
            [&](const String& objJson){

                StaticJsonDocument<1024> doc;
                if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

                const char* curId = doc["id"];

                if (curId && strcmp(curId, id) == 0) {
                    removed = true;
                    for (JsonPair kv : doc["params"].as<JsonObject>())
                        if (delN < 16) delKeys[delN++] = kv.value().as<uint32_t>();
                    return; // ❌ пропускаємо
                }

                if (!first) out.print(",");
                first = false;

                serializeJson(doc, out);
            });

            out.print("]}");
            out.close();

            if (!sdReplaceFile("/devices_tmp.json", "/devices.json", readOk)) {
                request->send(500, "application/json", "{\"error\":\"save fail\"}");
                return;
            }
            memoryStatusInvalidate();
            battMonInvalidate();
            restConfigInvalidate();
            if (delN) labelsRemove(delKeys, delN);

            if (!removed) {
                request->send(404, "application/json", "{\"error\":\"not found\"}");
                return;
            }

            clearAllCache();
            request->send(200, "application/json", "{\"status\":\"deleted\"}");
        }
    );
}
