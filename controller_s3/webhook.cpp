// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <ESP_SSLClient.h>
#include <ESPAsyncWebServer.h>
#include <vector>
#include "webhook.h"
#include "sd_manager.h"
#include "time_manager.h"
#include "debug_log.h"
#include "cloudsync.h"       // wifiClientBusy
#include "audio_notify.h"    // isAudioRunning
#include "notification.h"    // urlEncode
#include "data.h"            // getControlValue

extern ESP_SSLClient ssl_client;      // спільний з Telegram і хмарою: усі — лише з головного циклу
extern WiFiClient basic_client;
extern AsyncWebServer server;

#define WH_MASK "•••"

// ============================================================
// Налаштування з /webhooks.json
// ============================================================

struct HookCfg
{
    String url, method, type, body, header;
};

// Налаштування вебхука застосунку; false — немає або адреса порожня. Лише не всередині
// іншого parseJsonArrayFromFile (вкладене читання файлів)
static bool loadHook(const char* appId, HookCfg& cfg)
{
    bool found = false;
    if (!LittleFS.exists(WEBHOOKS_FILE)) return false;   // вебхуків ще немає — без помилки у журналі ядра

    parseJsonArrayFromFile(WEBHOOKS_FILE, "hooks", [&](const String& objJson) {
        if (found) return;
        DynamicJsonDocument d(2048);
        if (deserializeJson(d, objJson)) return;
        if (strcmp(d["app"] | "", appId)) return;

        cfg.url = d["url"] | "";
        cfg.method = d["method"] | "POST";
        cfg.type = d["type"] | "json";
        cfg.body = d["body"] | "";
        cfg.header = d["header"] | "";
        found = cfg.url.length() > 0;
    });

    return found;
}

// ============================================================
// Підстановки
// ============================================================

static void appendJsonEscaped(String& out, const char* s)
{
    for (; *s; s++)
    {
        char c = *s;
        switch (c)
        {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((uint8_t)c < 0x20)
                {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", (uint8_t)c);
                    out += b;
                }
                else out += c;
        }
    }
}

static void appendEncoded(String& out, const char* s, uint8_t enc)
{
    if (enc == 1) appendJsonEscaped(out, s);
    else if (enc == 2) out += urlEncode(String(s));
    else out += s;
}

// до 2 знаків без хвостових нулів: 1, 1.25, 211.3
static void fmtNum(char* buf, size_t size, float x)
{
    snprintf(buf, size, "%.2f", x);
    char* dot = strchr(buf, '.');
    if (!dot) return;
    char* end = buf + strlen(buf) - 1;
    while (end > dot && *end == '0') *end-- = 0;
    if (end == dot) *end = 0;
}

String webhookExpand(const char* tpl, const WebhookVars& vars, uint8_t enc)
{
    String out;
    if (!tpl) return out;
    out.reserve(strlen(tpl) + 64);

    for (const char* p = tpl; *p; )
    {
        if (*p != '{')
        {
            out += *p++;
            continue;
        }

        const char* end = strchr(p, '}');
        if (!end || end - p > 8)
        {
            out += *p++;
            continue;
        }

        char name[8];
        size_t n = end - p - 1;
        memcpy(name, p + 1, n);
        name[n] = 0;

        char num[24];
        bool known = true;

        if (!strcmp(name, "text")) appendEncoded(out, vars.text, enc);
        else if (!strcmp(name, "name")) appendEncoded(out, vars.name, enc);
        else if (!strcmp(name, "state")) appendEncoded(out, vars.state, enc);
        else if (!strcmp(name, "night")) out += isNightHours() ? "true" : "false";
        else if (!strcmp(name, "ts")) { snprintf(num, sizeof(num), "%lu", (unsigned long)vars.ts); out += num; }
        else if (name[0] == 'v' && name[1] >= '1' && name[1] < '1' + WH_VARS && !name[2])
        {
            uint8_t i = name[1] - '1';
            if (vars.vok & (1 << i)) fmtNum(num, sizeof(num), vars.v[i]);
            else strcpy(num, enc == 1 ? "null" : "--");   // у JSON — щоб вміст лишався правильним
            out += num;
        }
        else known = false;

        if (known) p = end + 1;
        else out += *p++;     // невідомі фігурні дужки (JSON-шаблон) — як є
    }

    return out;
}

// ============================================================
// Приховування секретів (сторінки бачать усі в домашній мережі)
// ============================================================

static bool secretParam(const String& name)
{
    String n = name;
    n.toLowerCase();
    return n.indexOf("key") >= 0 || n.indexOf("token") >= 0 || n.indexOf("secret") >= 0 ||
           n.indexOf("pass") >= 0 || n.indexOf("sig") >= 0;
}

// Адреса: токен бота Telegram (/bot<id>:<секрет>/) і значення параметрів key/token/secret/pass/sig
static String maskUrl(const String& url)
{
    String u = url;

    int b = u.indexOf("/bot");
    if (b >= 0)
    {
        int colon = u.indexOf(':', b);
        int slash = u.indexOf('/', b + 4);
        if (colon > 0 && (slash < 0 || colon < slash))
            u = u.substring(0, colon + 1) + WH_MASK + (slash > 0 ? u.substring(slash) : String());
    }

    int q = u.indexOf('?');
    if (q < 0) return u;

    String out = u.substring(0, q + 1);
    String rest = u.substring(q + 1);
    bool first = true;

    while (rest.length())
    {
        int amp = rest.indexOf('&');
        String part = amp >= 0 ? rest.substring(0, amp) : rest;
        rest = amp >= 0 ? rest.substring(amp + 1) : String();

        int eq = part.indexOf('=');
        if (eq > 0 && secretParam(part.substring(0, eq)))
            part = part.substring(0, eq + 1) + WH_MASK;

        if (!first) out += '&';
        out += part;
        first = false;
    }

    return out;
}

// Заголовок: «Назва: •••»
static String maskHeader(const String& h)
{
    int c = h.indexOf(':');
    if (c < 0 || h.substring(c + 1).length() == 0) return h;
    return h.substring(0, c + 1) + " " + WH_MASK;
}

// Поле зі сторінки: якщо це приховане збережене значення — повертаємо збережене
static String unmask(const String& incoming, const String& stored, String (*mask)(const String&))
{
    if (stored.length() && incoming.indexOf(WH_MASK) >= 0 && incoming == mask(stored)) return stored;
    return incoming;
}

// ============================================================
// Черга
// ============================================================

struct WhJob
{
    String host, path, header, body, ctype;
    uint16_t port = 443;
    bool https = true;
    bool get = false;
    bool test = false;
    uint32_t firstAt = 0;
    uint32_t nextAt = 0;
    char app[WH_APPID_MAX] = "";
};

static std::vector<WhJob> whQueue;

// тест зі сторінки: -1 — не було, 0 — чекає, >0 — HTTP-код, -2 — немає з'єднання.
// Запит тесту збирає задача вебсервера в окремий слот, у чергу його переносить головний цикл
static volatile int whTestCode = -1;
static WhJob whTestJob;
static volatile bool whTestPending = false;

// https://host[:port]/path?query → частини; false — адреса не http(s)
static bool splitUrl(const String& url, WhJob& j)
{
    String u = url;
    if (u.startsWith("https://")) { j.https = true; j.port = 443; u = u.substring(8); }
    else if (u.startsWith("http://")) { j.https = false; j.port = 80; u = u.substring(7); }
    else return false;

    int slash = u.indexOf('/');
    String hostPort = slash >= 0 ? u.substring(0, slash) : u;
    j.path = slash >= 0 ? u.substring(slash) : String("/");

    int colon = hostPort.indexOf(':');
    if (colon >= 0)
    {
        j.port = hostPort.substring(colon + 1).toInt();
        hostPort = hostPort.substring(0, colon);
    }
    j.host = hostPort;
    return j.host.length() > 0 && j.port > 0;
}

static const char* contentType(const String& type)
{
    if (type == "form") return "application/x-www-form-urlencoded";
    if (type == "text") return "text/plain; charset=utf-8";
    return "application/json";
}

// Зібрати запит за налаштуванням
static bool buildJob(const char* appId, const HookCfg& cfg, const WebhookVars& vars, bool test, WhJob& j)
{
    String url = webhookExpand(cfg.url.c_str(), vars, 2);
    if (!splitUrl(url, j))
    {
        debugLog(LOG_CTRL, "Вебхук %s: адреса не http(s)", appId);
        return false;
    }

    j.get = cfg.method == "GET";
    j.ctype = contentType(cfg.type);
    j.header = cfg.header;
    j.header.replace("\r", "");
    j.header.replace("\n", "");
    if (!j.get)
        j.body = webhookExpand(cfg.body.c_str(), vars,
                               cfg.type == "form" ? 2 : cfg.type == "text" ? 0 : 1);
    j.test = test;
    j.firstAt = millis();
    j.nextAt = j.firstAt;
    strlcpy(j.app, appId, sizeof(j.app));
    return true;
}

// Лише з головного циклу
static void enqueue(WhJob& j)
{
    if (whQueue.size() >= WH_QUEUE_SIZE)
    {
        debugLog(LOG_CTRL, "Вебхук: черга повна, найстаріший запит %s відкинуто", whQueue.front().app);
        whQueue.erase(whQueue.begin());
    }
    debugLog(LOG_CTRL, "Вебхук %s: у черзі (%s %s)", j.app, j.get ? "GET" : "POST", j.host.c_str());
    whQueue.push_back(j);
}

void webhookFire(const char* appId, const WebhookVars& vars)
{
    if (!appId || !*appId) return;

    HookCfg cfg;
    if (!loadHook(appId, cfg)) return;

    WhJob j;
    if (buildJob(appId, cfg, vars, false, j)) enqueue(j);
}

// Один запит: HTTP-код або -2 (немає з'єднання / відповіді)
static int sendJob(WhJob& j)
{
    Client& c = j.https ? (Client&)ssl_client : (Client&)basic_client;

    if (!c.connect(j.host.c_str(), j.port))
        return -2;

    // HTTP/1.0 — відповідь без chunked; читаємо лише рядок стану
    String req;
    req.reserve(j.path.length() + j.body.length() + j.header.length() + 200);
    req += j.get ? "GET " : "POST ";
    req += j.path;
    req += " HTTP/1.0\r\nHost: ";
    req += j.host;
    req += "\r\nUser-Agent: Domovyk\r\nConnection: close\r\n";
    if (j.header.length()) { req += j.header; req += "\r\n"; }
    if (!j.get)
    {
        req += "Content-Type: ";
        req += j.ctype;
        req += "\r\nContent-Length: ";
        req += String(j.body.length());
        req += "\r\n";
    }
    req += "\r\n";
    if (!j.get) req += j.body;

    c.print(req);
    req = String();

    uint32_t t0 = millis();
    while (!c.available() && c.connected() && millis() - t0 < WH_TIMEOUT_MS)
        delay(10);

    int code = -2;
    if (c.available())
    {
        String status = c.readStringUntil('\n');   // HTTP/1.1 200 OK
        if (status.length() > 12) code = status.substring(9, 12).toInt();
    }
    c.stop();
    return code;
}

// ============================================================
// «Керування пристроєм»: вихід увімкнено / вимкнено
// ============================================================

struct DcWatch
{
    char app[WH_APPID_MAX];
    char name[40];
    uint32_t key;
    int8_t last;     // -1 — ще не прочитано (перше значення — без події)
};

static std::vector<DcWatch> dcWatch;
static bool dcDirty = true;

void webhookAppsChanged()
{
    dcDirty = true;
}

static void reloadDcWatch()
{
    dcDirty = false;

    // застосунки з вебхуком
    std::vector<String> hooked;
    if (!LittleFS.exists(WEBHOOKS_FILE)) { dcWatch.clear(); return; }
    parseJsonArrayFromFile(WEBHOOKS_FILE, "hooks", [&](const String& objJson) {
        StaticJsonDocument<96> f;
        f["app"] = true;
        f["url"] = true;
        DynamicJsonDocument d(1024);
        if (deserializeJson(d, objJson, DeserializationOption::Filter(f))) return;
        if (strlen(d["url"] | "")) hooked.push_back(String(d["app"] | ""));
    });

    std::vector<DcWatch> prev;
    prev.swap(dcWatch);
    if (hooked.empty()) return;

    StaticJsonDocument<128> filter;
    filter["id"] = true;
    filter["typeId"] = true;
    filter["name"] = true;
    filter["controls"] = true;

    parseJsonArrayFromFile("/apps.json", "apps", [&](const String& objJson) {
        StaticJsonDocument<768> d;
        if (deserializeJson(d, objJson, DeserializationOption::Filter(filter))) return;
        if (strcmp(d["typeId"] | "", "device_control")) return;

        const char* id = d["id"] | "";
        bool has = false;
        for (auto& h : hooked) has = has || h == id;
        if (!has) return;

        JsonObject controls = d["controls"];
        if (controls.isNull() || !controls.size()) return;
        uint32_t key = (*controls.begin()).value().as<uint32_t>();
        if (!key) return;

        DcWatch w;
        strlcpy(w.app, id, sizeof(w.app));
        strlcpy(w.name, d["name"] | "", sizeof(w.name));
        w.key = key;
        w.last = -1;
        for (auto& p : prev)
            if (!strcmp(p.app, w.app) && p.key == w.key) w.last = p.last;
        dcWatch.push_back(w);
    });
}

static void dcWatchTick()
{
    static uint32_t lastRun = 0;
    if (millis() - lastRun < 2000) return;
    lastRun = millis();

    if (dcDirty) reloadDcWatch();

    for (auto& w : dcWatch)
    {
        int v;
        if (!getControlValue(w.key, v)) continue;
        int8_t s = v ? 1 : 0;
        if (w.last < 0) { w.last = s; continue; }
        if (s == w.last) continue;
        w.last = s;

        WebhookVars vars;
        vars.name = w.name;
        vars.state = s ? "on" : "off";
        vars.ts = isTimeValid() ? (uint32_t)time(nullptr) : 0;
        webhookFire(w.app, vars);
    }
}

// ============================================================
// Головний цикл
// ============================================================

void webhookProcess()
{
    dcWatchTick();

    if (whTestPending)
    {
        enqueue(whTestJob);
        whTestJob = WhJob();
        whTestPending = false;
    }

    if (whQueue.empty()) return;
    if (wifiClientBusy || isAudioRunning()) return;
    if (WiFi.status() != WL_CONNECTED) return;
    if (!heapOkForSsl()) return;

    uint32_t now = millis();
    size_t i = 0;
    for (; i < whQueue.size(); i++)
        if ((int32_t)(now - whQueue[i].nextAt) >= 0) break;
    if (i >= whQueue.size()) return;

    WhJob& j = whQueue[i];

    wifiClientBusy = true;
    int code = sendJob(j);
    wifiClientBusy = false;

    bool ok = code >= 200 && code < 400;
    debugLog(LOG_CTRL, "Вебхук %s: %s %s → %d", j.app, j.get ? "GET" : "POST", j.host.c_str(), code);

    if (j.test)
    {
        whTestCode = code;
        whQueue.erase(whQueue.begin() + i);
        return;
    }

    if (ok || now - j.firstAt >= WH_RETRY_WINDOW_MS)
    {
        if (!ok) debugLog(LOG_CTRL, "Вебхук %s: не доставлено за 10 хв, відкинуто", j.app);
        whQueue.erase(whQueue.begin() + i);
        return;
    }

    j.nextAt = now + WH_RETRY_GAP_MS;
}

// ============================================================
// API
// ============================================================

// Тіло POST може прийти кількома шматками — збираємо (до 4 КБ). Буфер — malloc:
// вебсервер сам звільняє _tempObject через free()
static const char* collectBody(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    if (total > 4096) return nullptr;
    if (index == 0)
    {
        free(request->_tempObject);
        request->_tempObject = malloc(total + 1);
    }
    char* buf = (char*)request->_tempObject;
    if (!buf || index + len > total) return nullptr;
    memcpy(buf + index, data, len);
    if (index + len != total) return nullptr;
    buf[total] = 0;
    return buf;
}

// Налаштування зі сторінки → HookCfg; приховані секрети — збереженими
static void cfgFromRequest(JsonObject b, const HookCfg& stored, HookCfg& cfg)
{
    cfg.url = unmask(String(b["url"] | ""), stored.url, maskUrl);
    cfg.method = strcmp(b["method"] | "POST", "GET") ? "POST" : "GET";
    const char* t = b["type"] | "json";
    cfg.type = !strcmp(t, "form") ? "form" : !strcmp(t, "text") ? "text" : "json";
    cfg.body = b["body"] | "";
    cfg.header = unmask(String(b["header"] | ""), stored.header, maskHeader);
}

static const char* cfgError(const HookCfg& c)
{
    if (c.url.length() > WH_URL_MAX) return "url too long";
    if (c.body.length() > WH_BODY_MAX) return "body too long";
    if (c.header.length() > WH_HEADER_MAX) return "header too long";
    if (c.url.length() && !c.url.startsWith("http://") && !c.url.startsWith("https://")) return "url must start with http(s)://";
    return nullptr;
}

static void handleSave(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total);
    if (!buf)
    {
        if (total > 4096 && index == 0) request->send(413, "application/json", "{\"error\":\"too large\"}");
        return;
    }

    DynamicJsonDocument b(3072);
    if (deserializeJson(b, buf))
    {
        request->send(400, "application/json", "{\"error\":\"bad json\"}");
        return;
    }

    const char* app = b["app"] | "";
    if (!*app || strlen(app) >= WH_APPID_MAX)
    {
        request->send(400, "application/json", "{\"error\":\"app required\"}");
        return;
    }

    SdLock sdGuard(500);
    if (!sdGuard)
    {
        request->send(503, "application/json", "{\"error\":\"sd busy\"}");
        return;
    }

    HookCfg stored;
    loadHook(app, stored);

    HookCfg cfg;
    cfgFromRequest(b.as<JsonObject>(), stored, cfg);
    const char* err = cfgError(cfg);
    if (err)
    {
        request->send(400, "application/json", String("{\"error\":\"") + err + "\"}");
        return;
    }

    File out = LittleFS.open("/webhooks_tmp.json", FILE_WRITE);
    if (!out)
    {
        request->send(500, "application/json", "{\"error\":\"write fail\"}");
        return;
    }

    out.print("{\"hooks\":[");
    bool first = true;

    bool readOk = !LittleFS.exists(WEBHOOKS_FILE) ||
        parseJsonArrayFromFile(WEBHOOKS_FILE, "hooks", [&](const String& objJson) {
            StaticJsonDocument<96> f;
            f["app"] = true;
            StaticJsonDocument<128> d;
            if (!deserializeJson(d, objJson, DeserializationOption::Filter(f)) &&
                !strcmp(d["app"] | "", app))
                return;                          // замінюємо нижче
            sdCopyRawObject(out, objJson, first);
        });

    // порожня адреса — вебхук прибрано
    if (cfg.url.length())
    {
        DynamicJsonDocument h(2048);
        h["app"] = app;
        h["url"] = cfg.url;
        h["method"] = cfg.method;
        h["type"] = cfg.type;
        h["body"] = cfg.body;
        if (cfg.header.length()) h["header"] = cfg.header;
        if (!first) out.print(",");
        serializeJson(h, out);
        first = false;
    }

    out.print("]}");
    out.close();

    if (!sdReplaceFile("/webhooks_tmp.json", WEBHOOKS_FILE, readOk))
    {
        request->send(500, "application/json", "{\"error\":\"save fail\"}");
        return;
    }

    dcDirty = true;
    debugLog(LOG_CTRL, "Вебхук %s: %s", app, cfg.url.length() ? "збережено" : "прибрано");
    request->send(200, "application/json", "{\"status\":\"ok\"}");
}

static void handleTest(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total);
    if (!buf)
    {
        if (total > 4096 && index == 0) request->send(413, "application/json", "{\"error\":\"too large\"}");
        return;
    }

    DynamicJsonDocument b(3072);
    if (deserializeJson(b, buf))
    {
        request->send(400, "application/json", "{\"error\":\"bad json\"}");
        return;
    }

    const char* app = b["app"] | "";
    if (strlen(app) >= WH_APPID_MAX)
    {
        request->send(400, "application/json", "{\"error\":\"bad app\"}");
        return;
    }

    HookCfg stored;
    if (*app)
    {
        SdLock sdGuard(500);
        if (!sdGuard)
        {
            request->send(503, "application/json", "{\"error\":\"sd busy\"}");
            return;
        }
        loadHook(app, stored);
    }

    HookCfg cfg;
    cfgFromRequest(b.as<JsonObject>(), stored, cfg);
    const char* err = cfgError(cfg);
    if (!err && !cfg.url.length()) err = "url required";
    if (err)
    {
        request->send(400, "application/json", String("{\"error\":\"") + err + "\"}");
        return;
    }

    if (whTestPending)
    {
        request->send(409, "application/json", "{\"error\":\"busy\"}");
        return;
    }

    // тестові значення: з полів сторінки (поточні значення умов), текст — тестовий
    WebhookVars vars;
    vars.name = b["name"] | "Тест";
    vars.text = b["text"] | "Тест вебхука";
    vars.state = "alert";
    vars.ts = isTimeValid() ? (uint32_t)time(nullptr) : 0;
    JsonArray v = b["v"];
    for (uint8_t i = 0; i < WH_VARS && i < v.size(); i++)
        if (v[i].is<float>()) { vars.v[i] = v[i].as<float>(); vars.vok |= 1 << i; }

    if (!buildJob(*app ? app : "test", cfg, vars, true, whTestJob))
    {
        request->send(400, "application/json", "{\"error\":\"bad url\"}");
        return;
    }
    whTestCode = 0;
    whTestPending = true;
    request->send(200, "application/json", "{\"status\":\"queued\"}");
}

void setupWebhookApi()
{
    // Конкретніші шляхи — першими: обробник «/api/webhook» перехоплює й «/api/webhook/…» (зіставлення за префіксом)
    server.on("/api/webhook/test", HTTP_GET, [](AsyncWebServerRequest* request) {
        int c = whTestCode;
        String out = "{\"state\":\"";
        out += c == -1 ? "idle" : c == 0 ? "wait" : (c >= 200 && c < 400) ? "done" : "error";
        out += "\",\"code\":";
        out += String(c > 0 ? c : 0);
        out += "}";
        request->send(200, "application/json", out);
    });

    server.on("/api/webhook/save", HTTP_POST, [](AsyncWebServerRequest* request) {}, NULL, handleSave);
    server.on("/api/webhook/test", HTTP_POST, [](AsyncWebServerRequest* request) {}, NULL, handleTest);

    // Налаштування вебхука застосунку: секрети — приховані
    server.on("/api/webhook", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!request->hasParam("app"))
        {
            request->send(400, "application/json", "{\"error\":\"app required\"}");
            return;
        }
        String app = request->getParam("app")->value();

        SdLock sdGuard(500);
        if (!sdGuard)
        {
            request->send(503, "application/json", "{\"error\":\"sd busy\"}");
            return;
        }

        HookCfg c;
        DynamicJsonDocument d(2048);
        d.to<JsonObject>();     // вебхука немає — {} (а не null)
        if (loadHook(app.c_str(), c))
        {
            d["url"] = maskUrl(c.url);
            d["method"] = c.method;
            d["type"] = c.type;
            d["body"] = c.body;
            d["header"] = maskHeader(c.header);
        }
        String out;
        serializeJson(d, out);
        request->send(200, "application/json", out);
    });

}
