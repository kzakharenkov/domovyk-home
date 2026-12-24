// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Вільні виводи плати: J5 (GPIO12, 13) і J6 (GPIO6, 7, 15, 16, 5, 14) — див. boardio.h.
// Карта /gpio_map.json маленька (8 записів) — читається цілком один раз і живе в ОЗП; нова карта зі
// сторінки застосовується в loop task (pinMode, devices.json), не в задачі AsyncTCP.
#include "boardio.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "core.h"
#include "drivers.h"
#include "labels.h"
#include "memory_status.h"
#include "server_applications.h"

extern AsyncWebServer server;

enum BoardioMode : uint8_t { BIO_OFF = 0, BIO_IN = 1, BIO_OUT = 2, BIO_AN = 3 };
enum BoardioPull : uint8_t { BIO_PULL_UP = 0, BIO_PULL_DOWN = 1, BIO_PULL_NONE = 2 };

struct BoardioPinInfo {
    uint8_t pin;
    const char* conn;    // роз'єм і контакт на платі controller-s3
    bool adapter;        // розведений і на перехіднику adapter-s3
    bool adc;            // АЦП1 — аналогові виміри не заважають Wi-Fi
};

static const BoardioPinInfo kPins[BOARDIO_PINS] = {
    { 12, "J5 · 2", false, false }, { 13, "J5 · 3", false, false },
    {  6, "J6 · 2", true,  true  }, {  7, "J6 · 3", true,  true  },
    { 15, "J6 · 4", true,  false }, { 16, "J6 · 5", true,  false },
    {  5, "J6 · 6", false, true  }, { 14, "J6 · 7", false, false },
};

#define BIO_UNIT_LEN   17      // 8 символів кирилицею + нуль
#define BIO_READ_MS    20
#define BIO_REFRESH_MS 1000    // і без змін — щоб значення не застаріло (timeout = pollInterval × 3)
#define BIO_ANALOG_MS  1000
#define BIO_ANALOG_N   16

struct BoardioPin {
    uint8_t mode;
    uint8_t pull;
    bool inv;
    bool bootOff;
    uint16_t deb;
    float k, b;
    char unit[BIO_UNIT_LEN];
    // стан
    bool raw, stable, known;
    uint32_t changedAt;
    float volts;
};

static BoardioPin cfg[BOARDIO_PINS];
static portMUX_TYPE bioMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool bioDirty = false;   // нову карту записано — застосувати в loop

static int pinIndex(uint8_t pin)
{
    for (int i = 0; i < BOARDIO_PINS; i++)
        if (kPins[i].pin == pin) return i;
    return -1;
}

// «gpio12» → індекс у kPins, -1 — не наш
static int nameIndex(const char* name)
{
    if (!name || strncmp(name, "gpio", 4) != 0) return -1;
    char* end = nullptr;
    long p = strtol(name + 4, &end, 10);
    if (end == name + 4 || *end || p < 0 || p > 48) return -1;
    return pinIndex((uint8_t)p);
}

static uint32_t keyOf(int i)
{
    char name[12];
    snprintf(name, sizeof(name), "gpio%u", kPins[i].pin);
    return makeKey(makeDataKey("GPIO", "1"), name);   // devkey системного пристрою — як у buildDeviceFromType
}

static void defaults(BoardioPin& c)
{
    memset(&c, 0, sizeof(c));
    c.deb = 50;
    c.k = 1;
    strlcpy(c.unit, "В", sizeof(c.unit));
}

static void parseEntry(JsonObjectConst e, BoardioPin& c, int i)
{
    defaults(c);
    uint8_t m = e["m"] | 0;
    if (m == BIO_AN && !kPins[i].adc) m = BIO_OFF;
    c.mode = m <= BIO_AN ? m : BIO_OFF;
    c.pull = e["pull"] | 0;
    if (c.pull > BIO_PULL_NONE) c.pull = BIO_PULL_UP;
    c.inv = e["inv"] | false;
    c.bootOff = e["bootOff"] | false;
    c.deb = constrain((int)(e["deb"] | 50), 0, 1000);
    c.k = e["k"] | 1.0f;
    c.b = e["b"] | 0.0f;
    strlcpy(c.unit, e["u"] | "В", sizeof(c.unit));
}

static void loadMap(BoardioPin* out)
{
    for (int i = 0; i < BOARDIO_PINS; i++) defaults(out[i]);
    File f = LittleFS.open(BOARDIO_MAP_FILE, "r");
    if (!f) return;
    StaticJsonDocument<2048> doc;   // 8 записів × ~120 Б
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err || doc.overflowed()) {
        debugLog(LOG_CORE, "Виводи плати: %s не прочитано (%s)", BOARDIO_MAP_FILE, err.c_str());
        return;
    }
    for (JsonObjectConst e : doc["pins"].as<JsonArrayConst>()) {
        int i = pinIndex(e["p"] | 255);
        if (i >= 0) parseEntry(e, out[i], i);
    }
}

static void applyPins(const BoardioPin* was)
{
    for (int i = 0; i < BOARDIO_PINS; i++) {
        BoardioPin& c = cfg[i];
        uint8_t pin = kPins[i].pin;
        bool same = was && was[i].mode == c.mode && was[i].pull == c.pull;
        if (same) continue;
        switch (c.mode) {
            case BIO_IN:
                pinMode(pin, c.pull == BIO_PULL_UP ? INPUT_PULLUP : c.pull == BIO_PULL_DOWN ? INPUT_PULLDOWN : INPUT);
                c.known = false;
                break;
            case BIO_OUT:
                digitalWrite(pin, LOW);   // збережений стан відновить HandleControlsCache
                pinMode(pin, OUTPUT);
                break;
            case BIO_AN:
                pinMode(pin, INPUT);
                analogSetPinAttenuation(pin, ADC_11db);   // 0–3,1 В
                break;
            default:
                pinMode(pin, INPUT);   // не використовується — високий імпеданс
                break;
        }
    }
}

void boardioSetup()
{
    SdLock sdGuard;
    loadMap(cfg);
    applyPins(nullptr);
    int n = 0;
    for (int i = 0; i < BOARDIO_PINS; i++) if (cfg[i].mode) n++;
    if (n) debugLog(LOG_CORE, "Виводи плати: увімкнено %d", n);
}

bool boardioWants(const char* name, bool control)
{
    int i = nameIndex(name);
    if (i < 0) return false;
    uint8_t m = cfg[i].mode;
    return control ? m == BIO_OUT : (m == BIO_IN || m == BIO_AN);
}

void boardioForEach(bool control, void (*fn)(const char* name, void* ctx), void* ctx)
{
    char name[12];
    for (int i = 0; i < BOARDIO_PINS; i++) {
        snprintf(name, sizeof(name), "gpio%u", kPins[i].pin);
        if (boardioWants(name, control)) fn(name, ctx);
    }
}

bool boardioWrite(const char* name, int value)
{
    int i = nameIndex(name);
    if (i < 0 || cfg[i].mode != BIO_OUT) return false;
    digitalWrite(kPins[i].pin, value ? HIGH : LOW);
    return true;
}

bool boardioBootOff(const char* name)
{
    int i = nameIndex(name);
    return i >= 0 && cfg[i].mode == BIO_OUT && cfg[i].bootOff;
}

// Нова карта: виводи, devices.json (параметри й керування системного пристрою), прибрати старі ключі
static void applyNewMap()
{
    BoardioPin was[BOARDIO_PINS];
    memcpy(was, cfg, sizeof(was));
    {
        SdLock sdGuard;
        loadMap(cfg);
    }
    applyPins(was);
    for (int i = 0; i < BOARDIO_PINS; i++) {
        if (was[i].mode == cfg[i].mode) continue;
        uint32_t key = keyOf(i);
        if (was[i].mode == BIO_IN || was[i].mode == BIO_AN) clearValue(key);
        if (was[i].mode == BIO_OUT) {
            deleteControl(key);
            digitalWrite(kPins[i].pin, LOW);
        }
    }
    ensureSystemDevices();   // completeSystemDevice додає / прибирає gpioN за картою
    memoryStatusInvalidate();
    debugLog(LOG_CORE, "Виводи плати: нову карту застосовано");
}

void boardioLoop()
{
    if (bioDirty) {
        bioDirty = false;
        applyNewMap();
    }

    static uint32_t lastRead = 0, lastRefresh = 0, lastAnalog = 0;
    uint32_t now = millis();
    if (now - lastRead < BIO_READ_MS) return;
    lastRead = now;

    bool refresh = now - lastRefresh >= BIO_REFRESH_MS;
    if (refresh) lastRefresh = now;
    bool analog = now - lastAnalog >= BIO_ANALOG_MS;
    if (analog) lastAnalog = now;

    for (int i = 0; i < BOARDIO_PINS; i++) {
        BoardioPin& c = cfg[i];
        if (c.mode == BIO_IN) {
            bool raw = (digitalRead(kPins[i].pin) == HIGH) != c.inv;
            if (!c.known) {
                c.raw = c.stable = raw;
                c.changedAt = now;
                c.known = true;
                setValue(keyOf(i), raw ? 1 : 0);
                continue;
            }
            if (raw != c.raw) {
                c.raw = raw;
                c.changedAt = now;
            }
            bool changed = c.raw != c.stable && now - c.changedAt >= c.deb;
            if (changed) c.stable = c.raw;
            if (changed || refresh) setValue(keyOf(i), c.stable ? 1 : 0);
        } else if (c.mode == BIO_AN && analog) {
            uint32_t sum = 0;
            for (int n = 0; n < BIO_ANALOG_N; n++) sum += analogReadMilliVolts(kPins[i].pin);
            c.volts = sum / (float)BIO_ANALOG_N / 1000.0f;
            setValue(keyOf(i), c.k * c.volts + c.b);
        }
    }
}

// ---------------------------------------------------------------- API

static void writeState(Print& out)
{
    out.print("{\"pins\":[");
    for (int i = 0; i < BOARDIO_PINS; i++) {
        BoardioPin c;
        portENTER_CRITICAL(&bioMux);
        c = cfg[i];
        portEXIT_CRITICAL(&bioMux);
        uint32_t key = keyOf(i);
        StaticJsonDocument<384> e;
        e["p"] = kPins[i].pin;
        e["c"] = kPins[i].conn;
        e["ad"] = kPins[i].adapter;
        e["adc"] = kPins[i].adc;
        e["m"] = c.mode;
        e["pull"] = c.pull;
        e["inv"] = c.inv;
        e["bootOff"] = c.bootOff;
        e["deb"] = c.deb;
        e["k"] = c.k;
        e["b"] = c.b;
        e["u"] = c.unit;
        e["key"] = key;
        if (c.mode == BIO_IN || c.mode == BIO_AN) {
            float v;
            if (getValue(key, v)) e["v"] = v;
            if (c.mode == BIO_AN) e["volts"] = c.volts;
        } else if (c.mode == BIO_OUT) {
            e["v"] = digitalRead(kPins[i].pin) == HIGH ? 1 : 0;
        }
        if (i) out.print(",");
        serializeJson(e, out);
    }
    out.print("]}");
}

static char* collectBody(AsyncWebServerRequest* request, uint8_t* data, size_t len,
                         size_t index, size_t total, size_t maxLen)
{
    if (index == 0) {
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

static void sendErr(AsyncWebServerRequest* request, int code, const char* msg)
{
    StaticJsonDocument<192> e;
    e["error"] = msg;
    String s;
    serializeJson(e, s);
    request->send(code, "application/json", s);
}

// {"pins":[{"p":6,"m":1,"pull":0,"inv":true,"deb":50,"bootOff":false,"k":1,"b":0,"u":"В","name":"…"},…]}
static void handleSave(AsyncWebServerRequest* request, char* body)
{
    DynamicJsonDocument in(4096);   // у heap: стек AsyncTCP малий
    if (deserializeJson(in, body) || in.overflowed()) { sendErr(request, 400, "bad json"); return; }
    JsonArray list = in["pins"];
    if (list.isNull()) { sendErr(request, 400, "немає pins"); return; }

    BoardioPin next[BOARDIO_PINS];
    for (int i = 0; i < BOARDIO_PINS; i++) defaults(next[i]);
    uint32_t lblKeys[BOARDIO_PINS];
    const char* lblNames[BOARDIO_PINS];
    uint8_t lblN = 0;

    for (JsonObject e : list) {
        int i = pinIndex(e["p"] | 255);
        if (i < 0) { sendErr(request, 400, "Невідомий вивід"); return; }
        if ((e["m"] | 0) == BIO_AN && !kPins[i].adc) {
            sendErr(request, 400, "Аналоговий вхід — лише на GPIO5, 6, 7");
            return;
        }
        const char* u = e["u"] | "В";
        if (strlen(u) >= BIO_UNIT_LEN) { sendErr(request, 400, "Одиниці — до 8 символів"); return; }
        const char* name = e["name"] | (const char*)nullptr;
        if (name && strlen(name) >= LABEL_NAME_LEN) { sendErr(request, 400, "Назва завелика"); return; }
        parseEntry(e, next[i], i);
        if (name && next[i].mode) {
            lblKeys[lblN] = keyOf(i);
            lblNames[lblN] = name;
            lblN++;
        }
    }

    // нові параметри займуть слоти кешу (виходи — /controls.json, не кеш)
    uint16_t added = 0, freed = 0;
    for (int i = 0; i < BOARDIO_PINS; i++) {
        bool wasP = cfg[i].mode == BIO_IN || cfg[i].mode == BIO_AN;
        bool nowP = next[i].mode == BIO_IN || next[i].mode == BIO_AN;
        if (nowP && !wasP) added++;
        if (wasP && !nowP) freed++;
    }
    uint16_t reserved = cacheSlotsReserved();
    uint16_t freeSlots = reserved < MAX_VALUES ? MAX_VALUES - reserved : 0;
    if (added > freeSlots + freed) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Немає вільних слотів: потрібно %u, вільно %u", added, freeSlots + freed);
        sendErr(request, 507, msg);
        return;
    }

    {
        SdLock sdGuard;
        if (!sdGuard) { sendErr(request, 503, "flash busy"); return; }
        File out = LittleFS.open("/gpio_map.tmp", FILE_WRITE);
        if (!out) { sendErr(request, 500, "write fail"); return; }
        out.print("{\"pins\":[");
        bool first = true;
        for (int i = 0; i < BOARDIO_PINS; i++) {
            const BoardioPin& c = next[i];
            if (!c.mode) continue;
            StaticJsonDocument<256> e;
            e["p"] = kPins[i].pin;
            e["m"] = c.mode;
            if (c.mode == BIO_IN) {
                e["pull"] = c.pull;
                e["inv"] = c.inv;
                e["deb"] = c.deb;
            } else if (c.mode == BIO_OUT) {
                e["bootOff"] = c.bootOff;
            } else {
                e["k"] = c.k;
                e["b"] = c.b;
                e["u"] = c.unit;
            }
            if (!first) out.print(",");
            first = false;
            serializeJson(e, out);
        }
        out.print("]}");
        out.close();
        if (!sdReplaceFile("/gpio_map.tmp", BOARDIO_MAP_FILE)) { sendErr(request, 500, "save fail"); return; }
    }

    if (lblN) labelsSet(lblKeys, lblNames, lblN);
    uint32_t goneKeys[BOARDIO_PINS];
    uint8_t goneN = 0;
    for (int i = 0; i < BOARDIO_PINS; i++)
        if (cfg[i].mode && !next[i].mode) goneKeys[goneN++] = keyOf(i);
    if (goneN) labelsRemove(goneKeys, goneN);   // вивід вимкнено — його назва більше не потрібна
    bioDirty = true;   // виводи й devices.json — у loop task
    debugLog(LOG_CORE, "Виводи плати: збережено карту");
    request->send(200, "application/json", "{\"status\":\"saved\"}");
}

void setupBoardioApi()
{
    server.on("/api/gpio", HTTP_GET, [](AsyncWebServerRequest* request) {
        static size_t sizeHint = 1536;
        sendJsonStream(request, sizeHint, [](Print& out) { writeState(out); });
    });
    server.on(
        "/api/gpio", HTTP_POST, [](AsyncWebServerRequest* request) {}, NULL,
        [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
            char* body = collectBody(request, data, len, index, total, 3072);
            if (!body) {
                if (index + len == total) sendErr(request, 413, "Запит завеликий або мало пам'яті");
                return;
            }
            handleSave(request, body);
        });
}
