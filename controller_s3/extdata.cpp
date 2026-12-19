// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "extdata.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "measurement.h"
#include "core.h"
#include "drivers.h"

extern AsyncWebServer server;

// =====================================================
// Конфігурація в ОЗП
// =====================================================
// REST-пристрої і обрані параметри перечитуються з devices.json / rest_map.json лише
// після змін (restConfigInvalidate), а не на кожен пакет. Обробник /api/data
// (задача AsyncTCP) читає таблицю пристроїв під restMux.

struct RestDevice
{
    char     id[24];
    char     addr[REST_ADDR_LEN];
    uint32_t devkey;
    char     token[REST_TOKEN_LEN];     // порожній — пристрій шле без токена
    bool     hasSample;
    bool     wantSample;                // «Оновити зразок»: записати наступний пакет
};

struct RestParam
{
    uint32_t devkey;
    uint32_t key;
    char     path[REST_PATH_LEN];
    char     label[REST_LABEL_LEN];
    float    err;                       // значення «датчик не відповів» — не записуємо
    bool     hasErr;
    uint8_t  type;
};

static RestDevice restDevs[REST_MAX_DEVICES];
static uint8_t restDevCount = 0;
static RestParam restParams[REST_MAX_PARAMS];
static uint8_t restParamCount = 0;
static portMUX_TYPE restMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool restDirty = true;

// =====================================================
// Прийнятий пакет
// =====================================================
// Один статичний буфер замість String на кожен пакет — без фрагментації heap.
// Поки restPending, буфер належить loop(); новий пакет у цей час отримує 503.

static char restBuf[REST_BODY_MAX + 1];
static size_t restLen = 0;
static char restAddr[REST_ADDR_LEN];
static volatile bool restPending = false;
static AsyncWebServerRequest* restOwner = nullptr;   // чий body зараз складаємо
static uint32_t restOwnerTs = 0;

#define REST_OWNER_TIMEOUT 3000   // обірване з'єднання не блокує буфер назавжди

void restConfigInvalidate()
{
    restDirty = true;
}

// =====================================================
// Шлях до значення: "boiler.temp", "temps[6]", "a.b[0].c"
// =====================================================

// Наступний крок шляху: ключ об'єкта (index = -1) або індекс масиву
static bool nextStep(const char*& p, char* key, size_t keyLen, int& index)
{
    index = -1;

    if (*p == '.') p++;

    if (*p == '[')
    {
        p++;
        if (!isdigit((uint8_t)*p)) return false;

        index = 0;
        while (isdigit((uint8_t)*p)) index = index * 10 + (*p++ - '0');

        if (*p != ']') return false;
        p++;
        return true;
    }

    size_t n = 0;
    while (*p && *p != '.' && *p != '[')
    {
        if (n + 1 >= keyLen) return false;
        key[n++] = *p++;
    }
    key[n] = 0;

    return n > 0;
}

static bool pathValid(const char* path)
{
    if (!path || !*path || strlen(path) >= REST_PATH_LEN) return false;

    const char* p = path;
    char key[REST_PATH_LEN];
    int index;

    while (*p)
        if (!nextStep(p, key, sizeof(key), index)) return false;

    return true;
}

// Додає шлях у фільтр ArduinoJson. Фільтр масиву ([0]) діє на всі його елементи,
// тож "temps[6]" пропускає весь масив temps — для кількох чисел це дрібниця
static bool addFilterPath(JsonVariant cur, const char* path)
{
    const char* p = path;
    char key[REST_PATH_LEN];
    int index;

    while (*p)
    {
        if (!nextStep(p, key, sizeof(key), index)) return false;

        if (cur.is<bool>()) return true;          // предок уже береться цілком

        JsonVariant next;

        if (index < 0)
        {
            if (cur.isNull()) cur.to<JsonObject>();
            if (!cur.is<JsonObject>()) return false;
            next = cur.getOrAddMember(key);       // char* — ArduinoJson копіює
        }
        else
        {
            if (cur.isNull()) cur.to<JsonArray>();
            if (!cur.is<JsonArray>()) return false;
            next = cur.getOrAddElement(0);
        }

        if (!*p)
        {
            next.set(true);                       // лист перекриває глибші шляхи
            return true;
        }

        cur = next;
    }

    return true;
}

static JsonVariantConst resolvePath(JsonVariantConst cur, const char* path)
{
    const char* p = path;
    char key[REST_PATH_LEN];
    int index;

    while (*p)
    {
        if (!nextStep(p, key, sizeof(key), index)) return JsonVariantConst();

        cur = index < 0 ? cur[(const char*)key] : cur[index];
        if (cur.isNull()) return cur;
    }

    return cur;
}

// =====================================================
// Завантаження конфігурації
// =====================================================

static void restSamplePath(const char* addr, char* out, size_t len)
{
    snprintf(out, len, "/rest_sample_%s.json", addr);
}

// Перший запуск нової схеми: обрані параметри REST_100 = ті, що раніше розбиралися
// в коді. Імена ті самі — ключі не змінюються, apps.json працює як і раніше
static void writeDefaultMap()
{
    static const char* const defMap =
        "{\"map\":["
        "{\"dev\":\"REST_100\",\"name\":\"pump\",\"path\":\"pump\",\"label\":\"Насос\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"HeatingT\",\"path\":\"boiler.temp\",\"label\":\"Температура котла\",\"type\":1},"
        "{\"dev\":\"REST_100\",\"name\":\"HeatingPressure\",\"path\":\"boiler.pressure\",\"label\":\"Тиск опалення\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"gazboier\",\"path\":\"boiler.status\",\"label\":\"Газовий котел\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"generator\",\"path\":\"generator.status\",\"label\":\"Генератор\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"pantryDoor\",\"path\":\"doors[0]\",\"label\":\"Двері комори\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"frontDoor\",\"path\":\"doors[2]\",\"label\":\"Вхідні двері\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"yardDoor\",\"path\":\"doors[1]\",\"label\":\"Двері у двір\",\"type\":5},"
        "{\"dev\":\"REST_100\",\"name\":\"boiler_load\",\"path\":\"boiler.load\",\"label\":\"Навантаження котла\",\"type\":6}"
        "]}";

    SdLock sdGuard;
    if (!sdGuard) return;

    File out = LittleFS.open("/rest_map.tmp", FILE_WRITE);
    if (!out) return;

    out.print(defMap);
    out.close();

    sdReplaceFile("/rest_map.tmp", REST_MAP_FILE);
    debugLog(LOG_CORE, "REST: створено %s з параметрами REST_100", REST_MAP_FILE);
}

static void loadRestConfig()
{
    restDirty = false;

    // ===== пристрої =====
    StaticJsonDocument<128> devFilter;
    devFilter["id"] = true;
    devFilter["interface"] = true;
    devFilter["addr"] = true;
    devFilter["devkey"] = true;
    devFilter["token"] = true;

    uint8_t nDev = 0;

    parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson)
    {
        if (nDev >= REST_MAX_DEVICES) return;

        StaticJsonDocument<384> doc;
        if (deserializeJson(doc, objJson, DeserializationOption::Filter(devFilter))) return;

        if (strcmp(doc["interface"] | "", "REST") != 0) return;

        RestDevice d;
        memset(&d, 0, sizeof(d));

        strlcpy(d.id, doc["id"] | "", sizeof(d.id));
        strlcpy(d.addr, doc["addr"] | "1", sizeof(d.addr));
        strlcpy(d.token, doc["token"] | "", sizeof(d.token));
        d.devkey = doc["devkey"] | 0u;
        if (!d.devkey) d.devkey = makeDataKey("REST", d.addr);

        char path[40];
        restSamplePath(d.addr, path, sizeof(path));
        d.hasSample = LittleFS.exists(path);

        // прохання «оновити зразок» переживає перечитування
        portENTER_CRITICAL(&restMux);
        for (uint8_t i = 0; i < restDevCount; i++)
            if (strcmp(restDevs[i].addr, d.addr) == 0) d.wantSample = restDevs[i].wantSample;
        portEXIT_CRITICAL(&restMux);

        // таблицю читає задача AsyncTCP — записуємо під замком, по одному пристрою
        portENTER_CRITICAL(&restMux);
        restDevs[nDev] = d;
        portEXIT_CRITICAL(&restMux);
        nDev++;
    });

    portENTER_CRITICAL(&restMux);
    restDevCount = nDev;
    portEXIT_CRITICAL(&restMux);

    // ===== обрані параметри =====
    bool haveRest100 = false;
    for (uint8_t i = 0; i < nDev; i++)
        if (strcmp(restDevs[i].id, "REST_100") == 0) haveRest100 = true;

    if (!LittleFS.exists(REST_MAP_FILE) && haveRest100) writeDefaultMap();

    uint8_t nPar = 0;

    parseJsonArrayFromFile(REST_MAP_FILE, "map",
    [&](const String& objJson)
    {
        if (nPar >= REST_MAX_PARAMS) return;

        StaticJsonDocument<512> doc;
        if (deserializeJson(doc, objJson)) return;

        const char* devId = doc["dev"] | "";
        const char* name = doc["name"] | "";
        const char* path = doc["path"] | "";

        if (!*name || !pathValid(path)) return;

        uint32_t devkey = 0;
        for (uint8_t i = 0; i < nDev; i++)
            if (strcmp(restDevs[i].id, devId) == 0) devkey = restDevs[i].devkey;

        if (!devkey) return;   // пристрій видалено — його параметри ігноруємо

        RestParam p;
        memset(&p, 0, sizeof(p));

        p.devkey = devkey;
        p.key = makeKey(devkey, name);
        strlcpy(p.path, path, sizeof(p.path));
        strlcpy(p.label, doc["label"] | name, sizeof(p.label));
        p.type = doc["type"] | 0;
        p.hasErr = doc.containsKey("err");
        p.err = doc["err"] | 0.0f;

        portENTER_CRITICAL(&restMux);
        restParams[nPar] = p;
        portEXIT_CRITICAL(&restMux);
        nPar++;
    });

    portENTER_CRITICAL(&restMux);
    restParamCount = nPar;
    portEXIT_CRITICAL(&restMux);

    debugLog(LOG_CORE, "REST: пристроїв %u, обраних параметрів %u", nDev, nPar);
}

static int findDevByAddr(const char* addr)
{
    for (uint8_t i = 0; i < restDevCount; i++)
        if (strcmp(restDevs[i].addr, addr) == 0) return i;
    return -1;
}

static int findDevById(const char* id)
{
    for (uint8_t i = 0; i < restDevCount; i++)
        if (strcmp(restDevs[i].id, id) == 0) return i;
    return -1;
}

bool restParamInfo(uint32_t key, char* label, size_t labelLen, uint8_t& type)
{
    bool found = false;

    portENTER_CRITICAL(&restMux);
    for (uint8_t i = 0; i < restParamCount; i++)
    {
        if (restParams[i].key != key) continue;

        strlcpy(label, restParams[i].label, labelLen);
        type = restParams[i].type;
        found = true;
        break;
    }
    portEXIT_CRITICAL(&restMux);

    return found;
}

// =====================================================
// Обробка пакета (loop)
// =====================================================

static bool saveSample(const char* addr)
{
    SdLock sdGuard;
    if (!sdGuard) return false;

    File out = LittleFS.open("/rest_sample.tmp", FILE_WRITE);
    if (!out) return false;

    size_t written = out.write((const uint8_t*)restBuf, restLen);
    out.close();

    if (written != restLen)
    {
        LittleFS.remove("/rest_sample.tmp");
        return false;
    }

    char path[40];
    restSamplePath(addr, path, sizeof(path));

    return sdReplaceFile("/rest_sample.tmp", path);
}

void processRestData()
{
    if (restDirty) loadRestConfig();

    if (!restPending) return;

    int di = findDevByAddr(restAddr);

    // ===== невідомий пристрій: кандидат лише під час провізії =====
    if (di < 0)
    {
        if (isProvisioningActive())
        {
            saveSample(restAddr);
            enqueueRestCandidate(restAddr);
            debugLog(LOG_PROVISION, "REST: кандидат addr=%s", restAddr);
        }
        restPending = false;
        return;
    }

    RestDevice& dev = restDevs[di];

    if (!dev.hasSample || dev.wantSample)
    {
        if (saveSample(dev.addr))
        {
            dev.hasSample = true;
            dev.wantSample = false;
            debugLog(LOG_CORE, "REST: зразок пакета %s збережено (%u Б)", dev.id, (unsigned)restLen);
        }
    }

    // ===== фільтр з обраних шляхів =====
    StaticJsonDocument<1536> filter;
    JsonVariant root = filter.to<JsonObject>();
    bool any = false;

    for (uint8_t i = 0; i < restParamCount; i++)
    {
        if (restParams[i].devkey != dev.devkey) continue;
        if (addFilterPath(root, restParams[i].path)) any = true;
    }

    if (!any)
    {
        restPending = false;
        return;
    }

    if (filter.overflowed())
        debugLog(LOG_CORE, "REST: фільтр %s переповнено", dev.id);

    // const char* — ArduinoJson не змінює буфер; копіюються лише ключі, що пройшли фільтр
    StaticJsonDocument<1024> doc;
    DeserializationError err = deserializeJson(doc, (const char*)restBuf, restLen,
                                               DeserializationOption::Filter(filter));

    if (err)
    {
        debugLog(LOG_CORE, "REST: пакет %s не розібрано: %s", dev.id, err.c_str());
        restPending = false;
        return;
    }

    if (doc.overflowed())
        debugLog(LOG_CORE, "REST: пакет %s не вмістився, частину параметрів втрачено", dev.id);

    for (uint8_t i = 0; i < restParamCount; i++)
    {
        const RestParam& p = restParams[i];
        if (p.devkey != dev.devkey) continue;

        JsonVariantConst v = resolvePath(doc.as<JsonVariantConst>(), p.path);

        float val;
        if (v.is<bool>()) val = v.as<bool>() ? 1 : 0;
        else if (v.is<float>()) val = v.as<float>();
        else continue;                           // немає в пакеті або не число

        // датчик не відповів — не пишемо; параметр стане offline за тайм-аутом
        if (p.hasErr && fabs(val - p.err) < 0.001f) continue;

        setValue(p.key, val);
    }

    restPending = false;
}

// =====================================================
// HTTP
// =====================================================

static bool addrValid(const String& a)
{
    if (a.length() == 0 || a.length() >= REST_ADDR_LEN) return false;

    for (size_t i = 0; i < a.length(); i++)
        if (!isalnum((uint8_t)a[i])) return false;

    return true;
}

static void setupDataApi()
{
    server.on(
        "/api/data",
        HTTP_POST,
        [](AsyncWebServerRequest *request) {},
        NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
        {
            if (index == 0)
            {
                if (total > REST_BODY_MAX)
                {
                    request->send(413, "text/plain", "TOO BIG");
                    return;
                }

                String addr = request->hasParam("addr") ? request->getParam("addr")->value() : String("1");
                if (!addrValid(addr))
                {
                    request->send(400, "text/plain", "BAD ADDR");
                    return;
                }

                String token;
                if (request->hasHeader("X-Token")) token = request->header("X-Token");
                else if (request->hasParam("token")) token = request->getParam("token")->value();

                // токен заданий на картці пристрою — перевіряємо; не заданий — приймаємо (вразливо)
                bool tokenOk = true;
                portENTER_CRITICAL(&restMux);
                int di = findDevByAddr(addr.c_str());
                if (di >= 0 && restDevs[di].token[0])
                    tokenOk = strcmp(restDevs[di].token, token.c_str()) == 0;
                portEXIT_CRITICAL(&restMux);

                if (!tokenOk)
                {
                    request->send(401, "text/plain", "BAD TOKEN");
                    return;
                }

                if (restPending ||
                    (restOwner && restOwner != request && millis() - restOwnerTs < REST_OWNER_TIMEOUT))
                {
                    request->send(503, "text/plain", "BUSY");
                    return;
                }

                restOwner = request;
                restOwnerTs = millis();
                restLen = 0;
                strlcpy(restAddr, addr.c_str(), sizeof(restAddr));
            }

            if (restOwner != request) return;    // запит уже відхилено

            if (index + len > REST_BODY_MAX) return;
            memcpy(restBuf + index, data, len);

            if (index + len != total) return;    // чекаємо решту body

            restLen = total;
            restBuf[restLen] = 0;
            restOwner = nullptr;
            restPending = true;                  // далі — processRestData() у loop()

            request->send(200, "text/plain", "OK");
        });
}

// Тіло POST, складене з кількох частин, у request->_tempObject (звільняє сам сервер)
static char* collectBody(AsyncWebServerRequest *request, uint8_t *data, size_t len,
                         size_t index, size_t total, size_t maxLen)
{
    if (index == 0)
    {
        if (total > maxLen || !heapOkForHeavyTask()) return nullptr;
        request->_tempObject = malloc(total + 1);
    }

    char* buf = (char*)request->_tempObject;
    if (!buf) return nullptr;

    memcpy(buf + index, data, len);
    if (index + len != total) return nullptr;

    buf[total] = 0;
    return buf;
}

static bool nameValid(const char* n)
{
    size_t len = strlen(n);
    if (len == 0 || len >= REST_NAME_LEN) return false;

    for (size_t i = 0; i < len; i++)
        if (!isalnum((uint8_t)n[i]) && n[i] != '_') return false;

    return true;
}

// Зберегти обрані параметри пристрою: params у devices.json + записи в rest_map.json
static void handleRestMapSave(AsyncWebServerRequest *request, char* body)
{
    DynamicJsonDocument in(4096);

    // char* — розбір без копіювання рядків, вони лишаються в body
    if (deserializeJson(in, body) || in.overflowed())
    {
        request->send(400, "application/json", "{\"error\":\"bad json\"}");
        return;
    }

    const char* devId = in["dev"] | "";
    JsonArray list = in["params"];

    portENTER_CRITICAL(&restMux);
    int di = findDevById(devId);
    uint32_t devkey = di >= 0 ? restDevs[di].devkey : 0;
    uint8_t otherParams = 0;
    for (uint8_t i = 0; i < restParamCount; i++)
        if (restParams[i].devkey != devkey) otherParams++;
    portEXIT_CRITICAL(&restMux);

    if (di < 0 || list.isNull())
    {
        request->send(404, "application/json", "{\"error\":\"Пристрій не знайдено\"}");
        return;
    }

    // ===== перевірка =====
    for (size_t i = 0; i < list.size(); i++)
    {
        JsonObject p = list[i];
        const char* name = p["name"] | "";
        const char* path = p["path"] | "";

        if (!nameValid(name))
        {
            request->send(400, "application/json",
                "{\"error\":\"Ім'я параметра: латиниця, цифри, _, до 23 символів\"}");
            return;
        }

        if (!pathValid(path))
        {
            request->send(400, "application/json", "{\"error\":\"Некоректний шлях у пакеті\"}");
            return;
        }

        for (size_t j = 0; j < i; j++)
        {
            if (strcmp(list[j]["name"] | "", name) == 0)
            {
                request->send(400, "application/json", "{\"error\":\"Імена параметрів повторюються\"}");
                return;
            }
        }
    }

    if (otherParams + list.size() > REST_MAX_PARAMS)
    {
        char msg[128];
        snprintf(msg, sizeof(msg),
            "{\"error\":\"Забагато параметрів: на всі REST-пристрої не більше %d\"}", REST_MAX_PARAMS);
        request->send(413, "application/json", msg);
        return;
    }

    SdLock sdGuard;
    if (!sdGuard)
    {
        request->send(503, "application/json", "{\"error\":\"sd busy\"}");
        return;
    }

    // ===== 1. devices.json: params пристрою = обрані імена =====
    File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
    if (!out)
    {
        request->send(500, "application/json", "{\"error\":\"write fail\"}");
        return;
    }

    out.print("{\"devices\":[");

    bool first = true;
    bool found = false;
    bool tooBig = false;
    uint16_t added = 0;          // нові ключі — займуть слоти кешу
    uint16_t removedKeys = 0;
    uint32_t removed[REST_MAX_PARAMS];

    bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson)
    {
        if (found || objJson.indexOf(devId) < 0)
        {
            sdCopyRawObject(out, objJson, first);
            return;
        }

        // документи — у heap: стек задачі AsyncTCP малий, а зберігають рідко
        DynamicJsonDocument doc(3072);
        if (deserializeJson(doc, objJson) || strcmp(doc["id"] | "", devId) != 0)
        {
            sdCopyRawObject(out, objJson, first);
            return;
        }

        found = true;

        JsonObject old = doc["params"];

        for (JsonObject p : list)
            if (old.isNull() || !old.containsKey(p["name"].as<const char*>())) added++;

        if (!old.isNull())
        {
            for (JsonPair kv : old)
            {
                bool keep = false;
                for (JsonObject p : list)
                    if (strcmp(p["name"] | "", kv.key().c_str()) == 0) keep = true;

                if (!keep && removedKeys < REST_MAX_PARAMS)
                    removed[removedKeys++] = kv.value().as<uint32_t>();
            }
        }

        doc.remove("params");
        JsonObject params = doc.createNestedObject("params");

        for (JsonObject p : list)
        {
            const char* name = p["name"];
            params[name] = makeKey(devkey, name);
        }

        // запис пристрою має вміщатися в документи на 1 КБ, якими devices.json
        // читають інші модулі (HandleControlsCache, /api/values/list тощо)
        String s;
        serializeJson(doc, s);
        DynamicJsonDocument test(1024);
        if (doc.overflowed() || deserializeJson(test, s)) tooBig = true;

        if (!first) out.print(",");
        first = false;
        out.print(s);
    });

    out.print("]}");
    out.close();

    if (!found || tooBig)
    {
        LittleFS.remove("/devices_tmp.json");
        if (!found) request->send(404, "application/json", "{\"error\":\"Пристрій не знайдено\"}");
        else request->send(413, "application/json",
            "{\"error\":\"Запис пристрою завеликий: зменшіть кількість параметрів\"}");
        return;
    }

    uint16_t reserved = cacheSlotsReserved();
    uint16_t freeSlots = reserved < MAX_VALUES ? MAX_VALUES - reserved : 0;
    if (added > freeSlots + removedKeys)
    {
        LittleFS.remove("/devices_tmp.json");
        char msg[160];
        snprintf(msg, sizeof(msg),
            "{\"error\":\"Немає вільних слотів: потрібно %u, вільно %u\"}",
            added, freeSlots + removedKeys);
        request->send(507, "application/json", msg);
        return;
    }

    if (!sdReplaceFile("/devices_tmp.json", "/devices.json", readOk))
    {
        request->send(500, "application/json", "{\"error\":\"save fail\"}");
        return;
    }

    // ===== 2. rest_map.json: інші пристрої як є + нові записи цього =====
    out = LittleFS.open("/rest_map.tmp", FILE_WRITE);
    if (!out)
    {
        request->send(500, "application/json", "{\"error\":\"write fail\"}");
        return;
    }

    out.print("{\"map\":[");
    first = true;

    StaticJsonDocument<32> devOnly;
    devOnly["dev"] = true;

    bool mapOk = parseJsonArrayFromFile(REST_MAP_FILE, "map",
    [&](const String& objJson)
    {
        StaticJsonDocument<64> d;
        if (!deserializeJson(d, objJson, DeserializationOption::Filter(devOnly)) &&
            strcmp(d["dev"] | "", devId) == 0) return;   // старі записи цього пристрою

        sdCopyRawObject(out, objJson, first);
    });

    for (JsonObject p : list)
    {
        StaticJsonDocument<256> e;
        e["dev"] = devId;
        e["name"] = p["name"];
        e["path"] = p["path"];
        const char* label = p["label"] | "";
        if (*label) e["label"] = label;
        e["type"] = p["type"] | 0;
        if (!p["err"].isNull()) e["err"] = p["err"].as<float>();

        if (!first) out.print(",");
        first = false;
        serializeJson(e, out);
    }

    out.print("]}");
    out.close();

    // rest_map.json може ще не існувати — тоді читати не було чого
    sdReplaceFile("/rest_map.tmp", REST_MAP_FILE, mapOk || !LittleFS.exists(REST_MAP_FILE));

    for (uint16_t i = 0; i < removedKeys; i++) clearValue(removed[i]);

    memoryStatusInvalidate();
    restConfigInvalidate();

    debugLog(LOG_CORE, "REST: %s — обрано параметрів %u", devId, list.size());
    request->send(200, "application/json", "{\"status\":\"saved\"}");
}

static void setupRestConfigApi()
{
    // Останній зразок пакета — файл як є
    server.on("/api/rest/sample", HTTP_GET, [](AsyncWebServerRequest *request)
    {
        String id = request->hasParam("dev") ? request->getParam("dev")->value() : String();

        char addr[REST_ADDR_LEN] = "";
        portENTER_CRITICAL(&restMux);
        int di = findDevById(id.c_str());
        if (di >= 0) strlcpy(addr, restDevs[di].addr, sizeof(addr));
        portEXIT_CRITICAL(&restMux);

        if (di < 0)
        {
            request->send(404, "application/json", "{\"error\":\"Пристрій не знайдено\"}");
            return;
        }

        char path[40];
        restSamplePath(addr, path, sizeof(path));

        if (!LittleFS.exists(path))
        {
            request->send(404, "application/json", "{\"error\":\"no sample\"}");
            return;
        }

        request->send(LittleFS, path, "application/json");
    });

    // Записати наступний пакет як новий зразок
    server.on("/api/rest/sample/refresh", HTTP_POST, [](AsyncWebServerRequest *request)
    {
        String id = request->hasParam("dev") ? request->getParam("dev")->value() : String();

        portENTER_CRITICAL(&restMux);
        int di = findDevById(id.c_str());
        if (di >= 0) restDevs[di].wantSample = true;
        portEXIT_CRITICAL(&restMux);

        if (di < 0) request->send(404, "application/json", "{\"error\":\"Пристрій не знайдено\"}");
        else request->send(200, "application/json", "{\"status\":\"waiting\"}");
    });

    // Обрані параметри пристрою — потоком із rest_map.json
    server.on("/api/rest/map", HTTP_GET, [](AsyncWebServerRequest *request)
    {
        String id = request->hasParam("dev") ? request->getParam("dev")->value() : String();

        AsyncResponseStream* res = request->beginResponseStream("application/json");

        res->print("{\"maxParams\":");
        res->print(REST_MAX_PARAMS);
        res->print(",\"otherParams\":");

        portENTER_CRITICAL(&restMux);
        int di = findDevById(id.c_str());
        uint32_t devkey = di >= 0 ? restDevs[di].devkey : 0;
        uint8_t other = 0;
        for (uint8_t i = 0; i < restParamCount; i++)
            if (restParams[i].devkey != devkey) other++;
        portEXIT_CRITICAL(&restMux);

        res->print(other);
        res->print(",\"params\":[");

        bool first = true;

        parseJsonArrayFromFile(REST_MAP_FILE, "map",
        [&](const String& objJson)
        {
            StaticJsonDocument<512> doc;
            if (deserializeJson(doc, objJson)) return;
            if (strcmp(doc["dev"] | "", id.c_str()) != 0) return;

            if (!first) res->print(",");
            first = false;
            serializeJson(doc, *res);
        });

        res->print("]}");
        request->send(res);
    });

    server.on(
        "/api/rest/map",
        HTTP_POST,
        [](AsyncWebServerRequest *request) {},
        NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
        {
            char* body = collectBody(request, data, len, index, total, 4096);

            if (!body)
            {
                if (index + len == total)
                    request->send(413, "application/json", "{\"error\":\"Запит завеликий або мало пам'яті\"}");
                return;
            }

            handleRestMapSave(request, body);
        });
}

void setupRestApi()
{
    loadRestConfig();   // таблиця токенів потрібна вже першому пакету
    setupDataApi();
    setupRestConfigApi();
}
