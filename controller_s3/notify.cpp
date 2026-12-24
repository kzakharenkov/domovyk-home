// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ESP_SSLClient.h>
#include <ESPAsyncWebServer.h>
#include <vector>
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "freertos/semphr.h"
#include "notify.h"
#include "notification.h"
#include "webhook.h"
#include "sd_manager.h"
#include "time_manager.h"
#include "debug_log.h"
#include "cloudsync.h"       // wifiClientBusy
#include "audio_notify.h"
#include "remote_audio.h"
#include "securityApi.h"
#include "web_server.h"      // checkUiAuth
#include "data.h"            // getValue, getControlValue, uiLang

extern ESP_SSLClient ssl_client;      // спільний з Telegram і хмарою: усі — лише з головного циклу
extern WiFiClient basic_client;
extern AsyncWebServer server;

// ============================================================
// Пам'ять: кеш сповіщень і каналів — у PSRAM (на S3 її досить); JSON великих документів — теж там
// ============================================================

struct PsAlloc
{
    void* allocate(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
    void deallocate(void* p) { heap_caps_free(p); }
    void* reallocate(void* p, size_t n) { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
};
typedef BasicJsonDocument<PsAlloc> PsJson;

#define NT_BYTES   601           // NOTIFY_TEXT_CHARS символів UTF-8 (кирилиця — 2 байти, емодзі — 4)
#define NAME_BYTES 64
#define SRC_BYTES  48
#define CHID_BYTES 8
#define PATH_BYTES 64
#define TOKEN_BYTES 100

enum : uint8_t { CH_NONE = 0, CH_TG, CH_VIBER, CH_SOUND, CH_VOICE, CH_HOOK };
static const char* const CH_TYPE[] = { "", "tg", "viber", "sound", "voice", "hook" };

static uint8_t chTypeOf(const char* s)
{
    for (uint8_t i = 1; i < sizeof(CH_TYPE) / sizeof(CH_TYPE[0]); i++)
        if (!strcmp(s, CH_TYPE[i])) return i;
    return CH_NONE;
}

struct Chan
{
    char id[CHID_BYTES];
    uint8_t type;
    char name[NAME_BYTES];
    char chat[32];                 // Telegram
    char from[NAME_BYTES];         // Viber: id суперадміна
    char host[NAME_BYTES];         // Звук: ім'я mDNS іншого контролера ("" — цей); Клавдія: адреса
    char url[WH_URL_MAX + 1];      // Вебхук: адреса
    char method[6];
    char ctype[6];
    char body[WH_BODY_MAX + 1];
    char header[WH_HEADER_MAX + 1];
    char token[TOKEN_BYTES];       // секрет (Telegram, Viber) — з /channel_keys.json
    int8_t vol;                    // Звук на цьому контролері: 0…100, -1 — гучність з налаштувань
};

struct Notif
{
    bool used;
    char name[NAME_BYTES];
    uint8_t nsrc;
    char src[NOTIFY_SRC_MAX][SRC_BYTES];
    uint8_t nch;
    char ch[CHANNEL_MAX][CHID_BYTES];
    char at[NT_BYTES], nt[NT_BYTES], vt[NT_BYTES];
    char aw[PATH_BYTES], nw[PATH_BYTES];
    bool normal, night, morning;
    uint16_t rep;                  // хв, 0 — без повтору
};

static Chan*  gCh = nullptr;
static uint8_t gChN = 0;
static Notif* gN = nullptr;        // [NOTIFY_MAX], індекс — slot
static volatile bool gReload = true;

static void* psCalloc(size_t n, size_t size)
{
    return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static Chan* findCh(const char* id)
{
    for (uint8_t i = 0; i < gChN; i++)
        if (!strcmp(gCh[i].id, id)) return &gCh[i];
    return nullptr;
}

static bool hasSrc(const Notif& n, const char* src)
{
    for (uint8_t i = 0; i < n.nsrc; i++)
        if (!strcmp(n.src[i], src)) return true;
    return false;
}

// Символів UTF-8 (не байтів)
static size_t utf8Len(const char* s)
{
    size_t n = 0;
    for (; *s; s++) if (((uint8_t)*s & 0xC0) != 0x80) n++;
    return n;
}

// Копія не довша за chars символів і size байтів, без розрізаної літери
static void utf8Copy(char* dst, size_t size, const char* src, size_t chars = (size_t)-1)
{
    size_t b = 0, c = 0;
    while (src[b] && b + 1 < size)
    {
        size_t l = 1;
        uint8_t ch = src[b];
        if (ch >= 0xF0) l = 4; else if (ch >= 0xE0) l = 3; else if (ch >= 0xC0) l = 2;
        if (b + l >= size || c >= chars) break;
        b += l;
        c++;
    }
    memcpy(dst, src, b);
    dst[b] = 0;
}

static bool en() { return !strcmp(uiLang, "en"); }

// ============================================================
// Завантаження з файлів (лише головний цикл)
// ============================================================

static void loadChannels()
{
    memset(gCh, 0, sizeof(Chan) * CHANNEL_MAX);
    gChN = 0;
    if (LittleFS.exists(CHANNELS_FILE))
        parseJsonArrayFromFile(CHANNELS_FILE, "channels", [&](const String& s) {
            if (gChN >= CHANNEL_MAX) return;
            PsJson d(4096);
            if (deserializeJson(d, s)) return;
            Chan& c = gCh[gChN];
            memset(&c, 0, sizeof(c));
            strlcpy(c.id, d["id"] | "", sizeof(c.id));
            c.type = chTypeOf(d["type"] | "");
            if (!c.id[0] || !c.type) return;
            strlcpy(c.name, d["name"] | "", sizeof(c.name));
            strlcpy(c.chat, d["chat"] | "", sizeof(c.chat));
            strlcpy(c.from, d["from"] | "", sizeof(c.from));
            strlcpy(c.host, d["host"] | "", sizeof(c.host));
            strlcpy(c.url, d["url"] | "", sizeof(c.url));
            strlcpy(c.method, d["method"] | "POST", sizeof(c.method));
            strlcpy(c.ctype, d["ctype"] | "json", sizeof(c.ctype));
            strlcpy(c.body, d["body"] | "", sizeof(c.body));
            strlcpy(c.header, d["header"] | "", sizeof(c.header));
            int vol = d["vol"] | -1;
            c.vol = vol >= 0 && vol <= 100 ? vol : -1;
            gChN++;
        });

    File f = LittleFS.open(CHANNEL_KEYS_FILE, "r");
    if (!f) return;
    PsJson k(4096);
    if (!deserializeJson(k, f))
        for (uint8_t i = 0; i < gChN; i++)
            strlcpy(gCh[i].token, k[gCh[i].id] | "", sizeof(gCh[i].token));
    f.close();
}

static void notifFromJson(JsonObject d, Notif& n)
{
    memset(&n, 0, sizeof(n));
    n.used = true;
    utf8Copy(n.name, sizeof(n.name), d["name"] | "");
    for (JsonVariant v : d["src"].as<JsonArray>())
        if (n.nsrc < NOTIFY_SRC_MAX && strlen(v | "")) strlcpy(n.src[n.nsrc++], v | "", SRC_BYTES);
    for (JsonVariant v : d["ch"].as<JsonArray>())
        if (n.nch < CHANNEL_MAX && strlen(v | "")) strlcpy(n.ch[n.nch++], v | "", CHID_BYTES);
    utf8Copy(n.at, NT_BYTES, d["at"] | "", NOTIFY_TEXT_CHARS);
    utf8Copy(n.nt, NT_BYTES, d["nt"] | "", NOTIFY_TEXT_CHARS);
    utf8Copy(n.vt, NT_BYTES, d["vt"] | "", NOTIFY_TEXT_CHARS);
    strlcpy(n.aw, d["aw"] | "", sizeof(n.aw));
    strlcpy(n.nw, d["nw"] | "", sizeof(n.nw));
    n.normal = d["normal"] | true;
    n.night = d["night"] | false;
    n.morning = d["morning"] | false;
    int rep = d["rep"] | 0;
    n.rep = rep >= 1 && rep <= 1440 ? rep : 0;
}

static void loadNotifs()
{
    memset(gN, 0, sizeof(Notif) * NOTIFY_MAX);
    if (!LittleFS.exists(NOTIFY_FILE)) return;
    parseJsonArrayFromFile(NOTIFY_FILE, "notifs", [&](const String& s) {
        PsJson d(8192);
        if (deserializeJson(d, s)) return;
        int slot = d["slot"] | -1;
        if (slot < 0 || slot >= NOTIFY_MAX || gN[slot].used) return;
        notifFromJson(d.as<JsonObject>(), gN[slot]);
    });
}

// ============================================================
// Журнал доставки (останні NOTIFY_LOG_MAX, PSRAM) і стан каналів
// ============================================================

enum : uint8_t { K_ALERT = 0, K_NORMAL, K_REPEAT, K_TEST, K_ON, K_OFF, K_MORNING };

// Коди результату: >0 — HTTP; 1 — звук поставлено; -2 — немає з'єднання; -3 — каналу немає; -4 — не доставлено
// за 10 хв; -5 — Viber відповів помилкою; -6 — немає токена / налаштування
struct LogE
{
    uint32_t ts;
    char notif[40];
    char ch[40];
    int16_t code;
    uint8_t kind;
    uint8_t tries;
};

static LogE* gLog = nullptr;
static uint8_t gLogHead = 0, gLogCount = 0;
static SemaphoreHandle_t gMx = nullptr;   // журнал, знімок тривог, стан каналів: loop пише, AsyncTCP читає

struct ChStat { char id[CHID_BYTES]; int16_t code; uint32_t ts; };
static ChStat gStat[CHANNEL_MAX];

static uint32_t unixNow() { return isTimeValid() ? (uint32_t)time(nullptr) : 0; }

static void logAdd(const char* notif, const Chan* c, const char* chName, int code, uint8_t kind, uint8_t tries)
{
    if (!gLog) return;
    xSemaphoreTake(gMx, portMAX_DELAY);
    LogE& e = gLog[gLogHead];
    e.ts = unixNow();
    utf8Copy(e.notif, sizeof(e.notif), notif ? notif : "");
    utf8Copy(e.ch, sizeof(e.ch), c ? c->name : (chName ? chName : ""));
    e.code = code;
    e.kind = kind;
    e.tries = tries;
    gLogHead = (gLogHead + 1) % NOTIFY_LOG_MAX;
    if (gLogCount < NOTIFY_LOG_MAX) gLogCount++;
    if (c)
    {
        int free = -1;
        for (int i = 0; i < CHANNEL_MAX; i++)
        {
            if (!strcmp(gStat[i].id, c->id)) { free = i; break; }
            if (free < 0 && !gStat[i].id[0]) free = i;
        }
        if (free >= 0)
        {
            strlcpy(gStat[free].id, c->id, CHID_BYTES);
            gStat[free].code = code;
            gStat[free].ts = e.ts;
        }
    }
    xSemaphoreGive(gMx);
}

static bool codeOk(int code) { return code == 1 || (code >= 200 && code < 400); }

// ============================================================
// Черга доставки
// ============================================================

struct Job
{
    char ch[CHID_BYTES];
    uint8_t kind;
    uint8_t tries;
    char notif[40];
    char name[NAME_BYTES];
    char state[8];
    uint32_t ts;
    float v[WH_VARS];
    uint8_t vok;
    String text;
    uint32_t firstAt, nextAt;
};

static std::vector<Job> gQ;

static void enqueueJob(const Chan& c, const char* notif, uint8_t kind, const WebhookVars& vars, const String& text)
{
    if (gQ.size() >= NOTIFY_QUEUE_MAX)
    {
        debugLog(LOG_TG, "Сповіщення: черга повна, найстаріше («%s» → %s) відкинуто", gQ.front().notif, gQ.front().ch);
        gQ.erase(gQ.begin());
    }
    Job j;
    strlcpy(j.ch, c.id, sizeof(j.ch));
    j.kind = kind;
    j.tries = 0;
    utf8Copy(j.notif, sizeof(j.notif), notif);
    utf8Copy(j.name, sizeof(j.name), vars.name ? vars.name : "");
    strlcpy(j.state, vars.state ? vars.state : "", sizeof(j.state));
    j.ts = vars.ts;
    memcpy(j.v, vars.v, sizeof(j.v));
    j.vok = vars.vok;
    j.text = text;
    j.firstAt = millis();
    j.nextAt = j.firstAt;
    gQ.push_back(j);
}

// ---------- HTTP (HTTP/1.0: відповідь без chunked)

struct Req
{
    bool https = true;
    String host;
    uint16_t port = 443;
    String path;
    String header;
    String ctype;
    String body;
    bool get = false;
};

// HTTP-код або -2; resp (cap > 0) — початок тіла відповіді
static int httpDo(const Req& r, char* resp, size_t cap)
{
    if (resp && cap) resp[0] = 0;
    if (r.https)
    {
        ssl_client.setClient(&basic_client);
        ssl_client.setInsecure();
        ssl_client.setBufferSizes(3072, 1024);
    }
    bool conn;
    if (r.https) conn = ssl_client.connect(r.host.c_str(), r.port);
    else if (r.host.endsWith(".local"))
    {
        // ім'я в локальній мережі (Клавдія — voicenode.local): mDNS-запит, до 2 с
        IPAddress ip = MDNS.queryHost(r.host.substring(0, r.host.length() - 6).c_str(), 2000);
        conn = ip != IPAddress() && basic_client.connect(ip, r.port, 3000);
    }
    else conn = basic_client.connect(r.host.c_str(), r.port, 3000);
    if (!conn) return -2;
    Client& c = r.https ? (Client&)ssl_client : (Client&)basic_client;

    String q;
    q.reserve(r.path.length() + r.body.length() + r.header.length() + 200);
    q += r.get ? "GET " : "POST ";
    q += r.path;
    q += " HTTP/1.0\r\nHost: ";
    q += r.host;
    q += "\r\nUser-Agent: Domovyk\r\nConnection: close\r\n";
    if (r.header.length()) { q += r.header; q += "\r\n"; }
    if (!r.get)
    {
        q += "Content-Type: ";
        q += r.ctype;
        q += "\r\nContent-Length: ";
        q += String(r.body.length());
        q += "\r\n";
    }
    q += "\r\n";
    if (!r.get) q += r.body;
    c.print(q);
    q = String();

    uint32_t t0 = millis();
    while (!c.available() && c.connected() && millis() - t0 < WH_TIMEOUT_MS) delay(10);

    int code = -2;
    if (c.available())
    {
        String status = c.readStringUntil('\n');   // HTTP/1.1 200 OK
        if (status.length() > 12) code = status.substring(9, 12).toInt();
        if (resp && cap > 1 && c.find("\r\n\r\n"))
        {
            size_t len = 0;
            t0 = millis();
            while (len + 1 < cap && millis() - t0 < 4000)
            {
                int a = c.available();
                if (a > 0) len += c.read((uint8_t*)resp + len, min((size_t)a, cap - 1 - len));
                else if (!c.connected()) break;
                else delay(5);
            }
            resp[len] = 0;
        }
    }
    c.stop();
    return code;
}

// Запит для каналу; false — канал не налаштовано (без токена тощо)
static bool buildReq(const Chan& c, const Job& j, Req& r)
{
    WebhookVars vars;
    vars.name = j.name;
    vars.state = j.state;
    vars.text = j.text.c_str();
    vars.ts = j.ts;
    memcpy(vars.v, j.v, sizeof(vars.v));
    vars.vok = j.vok;

    switch (c.type)
    {
    case CH_TG:
    {
        if (!c.token[0] || !c.chat[0]) return false;
        r.host = "api.telegram.org";
        r.path = String("/bot") + c.token + "/sendMessage";
        r.ctype = "application/json";
        PsJson b(j.text.length() + 256);
        b["chat_id"] = c.chat;
        b["text"] = j.text.c_str();
        serializeJson(b, r.body);
        return true;
    }
    case CH_VIBER:
    {
        if (!c.token[0] || !c.from[0]) return false;
        r.host = "chatapi.viber.com";
        r.path = "/pa/post";
        r.ctype = "application/json";
        r.header = String("X-Viber-Auth-Token: ") + c.token;
        PsJson b(j.text.length() + 384);
        b["auth_token"] = c.token;
        b["from"] = c.from;
        b["type"] = "text";
        b["text"] = j.text.c_str();
        serializeJson(b, r.body);
        return true;
    }
    case CH_VOICE:
    {
        if (!c.host[0]) return false;
        String h = c.host;
        if (h.startsWith("http://")) h = h.substring(7);
        int sl = h.indexOf('/');
        if (sl >= 0) h = h.substring(0, sl);
        int colon = h.indexOf(':');
        r.https = false;
        r.port = colon >= 0 ? h.substring(colon + 1).toInt() : 80;
        r.host = colon >= 0 ? h.substring(0, colon) : h;
        r.path = "/say";
        r.ctype = "application/x-www-form-urlencoded";
        char t[NT_BYTES];
        utf8Copy(t, sizeof(t), j.text.c_str(), NOTIFY_TEXT_CHARS);   // Клавдія приймає до 200 символів
        r.body = String("text=") + urlEncode(String(t));
        return true;
    }
    case CH_HOOK:
    {
        if (!c.url[0]) return false;
        String url = webhookExpand(c.url, vars, 2);
        if (!webhookSplitUrl(url, r.https, r.host, r.port, r.path)) return false;
        r.get = !strcmp(c.method, "GET");
        r.ctype = !strcmp(c.ctype, "form") ? "application/x-www-form-urlencoded"
                : !strcmp(c.ctype, "text") ? "text/plain; charset=utf-8" : "application/json";
        r.header = c.header;
        r.header.replace("\r", "");
        r.header.replace("\n", "");
        if (!r.get)
            r.body = webhookExpand(c.body, vars, !strcmp(c.ctype, "form") ? 2 : !strcmp(c.ctype, "text") ? 0 : 1);
        return true;
    }
    }
    return false;
}

static uint32_t gLastSend = 0;

static void deliver()
{
    if (gQ.empty()) return;
    if (wifiClientBusy || isAudioRunning()) return;
    if (WiFi.status() != WL_CONNECTED) return;
    uint32_t now = millis();
    if (now - gLastSend < 1000) return;   // по одному за секунду: решта циклу теж має жити

    size_t i = 0;
    for (; i < gQ.size(); i++)
        if ((int32_t)(now - gQ[i].nextAt) >= 0) break;
    if (i >= gQ.size()) return;
    Job& j = gQ[i];

    Chan* c = findCh(j.ch);
    if (!c)
    {
        logAdd(j.notif, nullptr, j.ch, -3, j.kind, j.tries);
        gQ.erase(gQ.begin() + i);
        return;
    }
    Req r;
    if (!buildReq(*c, j, r))
    {
        debugLog(LOG_TG, "Сповіщення «%s» → %s: канал не налаштовано", j.notif, c->name);
        logAdd(j.notif, c, nullptr, -6, j.kind, j.tries);
        gQ.erase(gQ.begin() + i);
        return;
    }
    if (r.https && !heapOkForSsl()) return;   // чекаємо пам'ять

    char resp[160];
    wifiClientBusy = true;
    int code = httpDo(r, c->type == CH_VIBER ? resp : nullptr, sizeof(resp));
    wifiClientBusy = false;
    r = Req();   // токен не тримаємо довше, ніж треба
    gLastSend = millis();
    j.tries++;

    // Viber відповідає 200 і на помилку: успіх — "status":0
    if (c->type == CH_VIBER && code == 200 && !strstr(resp, "\"status\":0"))
    {
        debugLog(LOG_TG, "Viber «%s»: %s", c->name, resp);
        code = -5;
    }
    bool ok = codeOk(code);
    debugLog(LOG_TG, "Сповіщення «%s» → %s: %d (спроба %u)", j.notif, c->name, code, j.tries);

    if (ok || j.kind == K_TEST || code == -5 || (code >= 400 && code < 500 && code != 429) ||
        gLastSend - j.firstAt >= NOTIFY_RETRY_WINDOW_MS)
    {
        int logCode = code;
        if (!ok && j.kind != K_TEST && gLastSend - j.firstAt >= NOTIFY_RETRY_WINDOW_MS) logCode = -4;
        logAdd(j.notif, c, nullptr, logCode, j.kind, j.tries);
        gQ.erase(gQ.begin() + i);
        return;
    }
    j.nextAt = gLastSend + NOTIFY_RETRY_GAP_MS;
}

// ============================================================
// Розсилка одного сповіщення
// ============================================================

static const char* defaultText(uint8_t kind, const WebhookVars& vars)
{
    if (vars.text && *vars.text) return "{text}";   // системні події: готовий текст прошивки
    bool e = en();
    switch (kind)
    {
    case K_NORMAL: return e ? "{name}: normal" : "{name}: норма";
    case K_ON: return e ? "{name}: on" : "{name}: увімкнено";
    case K_OFF: return e ? "{name}: off" : "{name}: вимкнено";
    default: return e ? "{name}: alert" : "{name}: тривога";
    }
}

// kind: K_ALERT/K_REPEAT/K_MORNING/K_ON — тексти тривоги; K_NORMAL/K_OFF — норми; K_TEST — тривоги з позначкою
static void sendNotif(const Notif& n, uint8_t kind, WebhookVars vars)
{
    bool alert = kind != K_NORMAL && kind != K_OFF;
    const char* tpl = alert ? n.at : n.nt;
    if (!*tpl) tpl = defaultText(kind, vars);
    String text = webhookExpand(tpl, vars, 0);
    String voice = alert && n.vt[0] ? webhookExpand(n.vt, vars, 0) : text;
    if (kind == K_TEST)
    {
        const char* mark = en() ? "(test) " : "(перевірка) ";
        text = mark + text;
        voice = mark + voice;
    }
    String vtext = text;   // для {text} у вебхуку — сам текст
    vars.text = vtext.c_str();
    if (!vars.state || !*vars.state) vars.state = alert ? "alert" : "normal";
    if (!vars.ts) vars.ts = unixNow();

    for (uint8_t i = 0; i < n.nch; i++)
    {
        Chan* c = findCh(n.ch[i]);
        if (!c) { logAdd(n.name, nullptr, n.ch[i], -3, kind, 0); continue; }
        if (c->type == CH_SOUND)
        {
            const char* path = alert ? n.aw : n.nw;
            if (!*path) continue;
            if (c->host[0]) remoteAudioSend(c->host, path);
            else audioEnqueue(path, c->vol);
            logAdd(n.name, c, nullptr, 1, kind, 1);
            continue;
        }
        enqueueJob(*c, n.name, kind, vars, c->type == CH_VOICE ? voice : text);
    }
}

// ============================================================
// Події застосунків (тривога / норма) — маски за slot, стан у RTC
// ============================================================

#define EV_ALERT     0x01
#define EV_SEEN      0x02   // застосунок оновив подію після старту
#define EV_RESTORED  0x04   // відновлено з RTC, ще не підтверджено
#define EV_DIRTY     0x08   // стан змінився — обробити
#define EV_ACKED     0x10   // «Прийнято» — без повторів
#define EV_INFO      0x20   // застосунок знайдено в apps.json (назва, умови)
#define EV_REMOVE    0x40

#define EV_RTC_MAX   16
#define EV_GRACE_MS  120000UL
#define EV_RETRY_MS  60000UL

struct Ev
{
    uint32_t id;
    uint16_t flags;
    uint32_t sent;        // slot: тривогу надіслано (тоді й норму)
    uint32_t silent;      // slot: змовчано вночі
    uint32_t since;       // Unix початку тривоги
    uint32_t first;       // Unix першого надсилання (повтори)
    uint32_t retryAt;
    uint32_t repBase;     // millis першого надсилання
    uint16_t repMin;      // остання оброблена хвилина повторів
    char app[SRC_BYTES];
    char name[NAME_BYTES];
    uint32_t key[WH_VARS];
    uint8_t nkey;
    uint8_t ctrlMask;
};

static std::vector<Ev> gEv;
static uint32_t gGraceEnd = 0;
static volatile bool gEvChanged = true;
static volatile int gActive = 0;

constexpr uint32_t EV_RTC_MAGIC = 0x4E544633;   // "NTF3": маски за slot (2.2.0)

struct RtcEv
{
    uint32_t magic;
    uint8_t count;
    uint8_t pad[3];
    uint32_t id[EV_RTC_MAX];
    uint16_t flags[EV_RTC_MAX];
    uint32_t sent[EV_RTC_MAX];
    uint32_t silent[EV_RTC_MAX];
    uint32_t since[EV_RTC_MAX];
    uint32_t crc;
};
static RTC_NOINIT_ATTR RtcEv rtcEv;

static void persistEvents()
{
    uint8_t n = 0;
    for (auto& e : gEv)
    {
        if (n >= EV_RTC_MAX) break;
        rtcEv.id[n] = e.id;
        rtcEv.flags[n] = e.flags & (EV_ALERT | EV_ACKED);
        rtcEv.sent[n] = e.sent;
        rtcEv.silent[n] = e.silent;
        rtcEv.since[n] = e.since;
        n++;
    }
    rtcEv.magic = EV_RTC_MAGIC;
    rtcEv.count = n;
    rtcEv.crc = rtcCrc32(&rtcEv, offsetof(RtcEv, crc));
    gEvChanged = true;
}

static void restoreEvents()
{
    if (esp_reset_reason() == ESP_RST_POWERON) return;
    if (rtcEv.magic != EV_RTC_MAGIC || rtcEv.count > EV_RTC_MAX ||
        rtcEv.crc != rtcCrc32(&rtcEv, offsetof(RtcEv, crc))) return;
    for (uint8_t i = 0; i < rtcEv.count; i++)
    {
        Ev e = {};
        e.id = rtcEv.id[i];
        e.flags = rtcEv.flags[i] | EV_RESTORED;
        e.sent = rtcEv.sent[i];
        e.silent = rtcEv.silent[i];
        e.since = rtcEv.since[i];
        gEv.push_back(e);
    }
    if (rtcEv.count)
    {
        gGraceEnd = (millis() + EV_GRACE_MS) | 1;
        debugLog(LOG_CORE, "Після рестарту відновлено тривог: %u", rtcEv.count);
    }
}

static Ev* findEv(uint32_t id)
{
    for (auto& e : gEv) if (e.id == id) return &e;
    return nullptr;
}

void updateNotification(uint32_t id, bool condition)
{
    Ev* e = findEv(id);
    if (!e)
    {
        if (!condition) return;
        Ev ev = {};
        ev.id = id;
        ev.flags = EV_ALERT | EV_SEEN | EV_DIRTY;
        ev.since = unixNow();
        gEv.push_back(ev);
        persistEvents();
        return;
    }

    e->flags |= EV_SEEN;
    bool was = e->flags & EV_ALERT;
    if (condition)
    {
        e->flags |= EV_ALERT;
        e->flags &= ~EV_RESTORED;
        if (!was) { e->flags |= EV_DIRTY; e->retryAt = 0; }
    }
    else if (e->flags & EV_RESTORED)
    {
        // пільговий період після рестарту: дані ще можуть бути не свіжими
    }
    else if (was)
    {
        e->flags &= ~EV_ALERT;
        e->flags |= EV_DIRTY;
        e->retryAt = 0;
    }
    else return;
    persistEvents();
}

bool notificationAlertActive(uint32_t id)
{
    Ev* e = findEv(id);
    return e && (e->flags & EV_ALERT);
}

void dropNotification(uint32_t id)
{
    for (size_t i = 0; i < gEv.size(); ++i)
        if (gEv[i].id == id)
        {
            gEv.erase(gEv.begin() + i);
            persistEvents();
            return;
        }
}

static void endGrace()
{
    if (!gGraceEnd || (int32_t)(millis() - gGraceEnd) < 0) return;
    gGraceEnd = 0;
    for (size_t i = 0; i < gEv.size(); )
    {
        Ev& e = gEv[i];
        if ((e.flags & EV_RESTORED) && !(e.flags & EV_SEEN)) { gEv.erase(gEv.begin() + i); continue; }
        e.flags &= ~EV_RESTORED;
        ++i;
    }
    persistEvents();
}

static void evVars(const Ev& e, WebhookVars& vars)
{
    vars.name = e.name;
    for (uint8_t i = 0; i < e.nkey && i < WH_VARS; i++)
    {
        bool ok = false;
        if (e.key[i])
        {
            if (e.ctrlMask & (1 << i)) { int s; ok = getControlValue(e.key[i], s); vars.v[i] = s; }
            else ok = getValue(e.key[i], vars.v[i]);
        }
        if (ok) vars.vok |= 1 << i;
    }
}

// Назва застосунку й ключі умов для подій без них — один прохід apps.json
static void loadEvInfo()
{
    bool need = false;
    for (auto& e : gEv) if (!(e.flags & EV_INFO)) need = true;
    if (!need) return;

    StaticJsonDocument<192> filter;
    filter["id"] = true;
    filter["name"] = true;
    filter["alert"]["id"] = true;
    filter["conds"][0]["key"] = true;
    filter["conds"][0]["src"] = true;
    parseJsonArrayFromFile("/apps.json", "apps", [&](const String& s) {
        StaticJsonDocument<1024> d;
        if (deserializeJson(d, s, DeserializationOption::Filter(filter))) return;
        // id тривоги в apps.json — рядок ("1792213994"): as<>, а не «| 0u» (той для рядка дає 0)
        uint32_t aid = d["alert"]["id"].as<uint32_t>();
        if (!aid) return;
        Ev* e = findEv(aid);
        if (!e || (e->flags & EV_INFO)) return;
        strlcpy(e->app, d["id"] | "", sizeof(e->app));
        utf8Copy(e->name, sizeof(e->name), d["name"] | "");
        e->nkey = 0;
        e->ctrlMask = 0;
        for (JsonObject c : d["conds"].as<JsonArray>())
        {
            if (e->nkey >= WH_VARS) break;
            if (!strcmp(c["src"] | "", "ctrl")) e->ctrlMask |= 1 << e->nkey;
            e->key[e->nkey++] = c["key"].as<uint32_t>();
        }
        e->flags |= EV_INFO;
        // відновлена після рестарту тривога, вже надіслана: повтори — з цього моменту
        if ((e->flags & EV_ALERT) && e->sent && !e->repBase) { e->repBase = millis() | 1; e->repMin = 0; }
        gEvChanged = true;
    });
}

// Подія застосунку: тривога (alert) або норма; morning — ніч минула, надіслати змовчане «якщо триває — вранці»
static void dispatchEv(Ev& e, bool alert, bool morning)
{
    bool night = isNightHours();
    WebhookVars vars;
    evVars(e, vars);
    for (uint8_t s = 0; s < NOTIFY_MAX; s++)
    {
        const Notif& n = gN[s];
        if (!n.used || !hasSrc(n, e.app)) continue;
        uint32_t bit = 1UL << s;
        if (alert)
        {
            if (morning)
            {
                if (!(e.silent & bit) || !n.morning || night) continue;
                e.silent &= ~bit;
                e.sent |= bit;
                sendNotif(n, K_MORNING, vars);
                continue;
            }
            if (e.sent & bit) continue;
            if (night && !n.night) { e.silent |= bit; continue; }
            e.sent |= bit;
            sendNotif(n, K_ALERT, vars);
        }
        else
        {
            if (!(e.sent & bit) || !n.normal) continue;
            if (night && !n.night) continue;
            sendNotif(n, K_NORMAL, vars);
        }
    }
    if (alert && e.sent && !e.repBase) { e.repBase = millis() | 1; e.repMin = 0; e.first = unixNow(); }
}

static void eventsPass()
{
    uint32_t now = millis();
    bool any = false, noInfo = false;
    for (auto& e : gEv)
    {
        if ((e.flags & EV_DIRTY) && (!e.retryAt || (int32_t)(now - e.retryAt) >= 0)) any = true;
        if (!(e.flags & EV_INFO)) noInfo = true;
    }
    // відновлені після рестарту тривоги (без назви й умов): довантажити раз на хвилину — для «Зараз»,
    // повторів і «вранці»
    static uint32_t lastInfo = 0;
    if (!any && noInfo && now - lastInfo >= EV_RETRY_MS)
    {
        lastInfo = now;
        loadEvInfo();
    }
    if (!any) return;

    lastInfo = now;
    loadEvInfo();

    for (auto& e : gEv)
    {
        if (!(e.flags & EV_DIRTY)) continue;
        if (e.retryAt && (int32_t)(now - e.retryAt) < 0) continue;
        if (!(e.flags & EV_INFO))
        {
            e.retryAt = (now + EV_RETRY_MS) | 1;   // застосунку з цією тривогою немає в apps.json — пізніше
            continue;
        }
        e.retryAt = 0;
        e.flags &= ~EV_DIRTY;
        bool alert = e.flags & EV_ALERT;
        dispatchEv(e, alert, false);
        if (!alert) e.flags |= EV_REMOVE;
    }

    for (size_t i = 0; i < gEv.size(); )
        if (gEv[i].flags & EV_REMOVE) gEv.erase(gEv.begin() + i); else ++i;
    persistEvents();
}

// Ніч минула — «якщо триває — надіслати вранці»
static void morningCheck()
{
    static int8_t wasNight = -1;
    bool night = isNightHours();
    if (wasNight == 1 && !night)
    {
        bool changed = false;
        for (auto& e : gEv)
            if ((e.flags & EV_ALERT) && e.silent && (e.flags & EV_INFO)) { dispatchEv(e, true, true); changed = true; }
        if (changed) persistEvents();
    }
    wasNight = night;
}

// Повтори «кожні N хв, поки триває» — до «Прийнято»; ніч поважають
static void repeatsTick()
{
    static uint32_t last = 0;
    if (millis() - last < 1000) return;
    last = millis();
    bool night = isNightHours();
    for (auto& e : gEv)
    {
        if (!(e.flags & EV_ALERT) || (e.flags & EV_ACKED) || !e.sent || !e.repBase || !(e.flags & EV_INFO)) continue;
        uint32_t m = (millis() - e.repBase) / 60000UL;
        if (m <= e.repMin) continue;
        e.repMin = m;
        WebhookVars vars;
        evVars(e, vars);
        for (uint8_t s = 0; s < NOTIFY_MAX; s++)
        {
            const Notif& n = gN[s];
            if (!n.used || !n.rep || !(e.sent & (1UL << s)) || m % n.rep) continue;
            if (night && !n.night) continue;
            sendNotif(n, K_REPEAT, vars);
        }
    }
}

// ============================================================
// Миттєві події: «Керування пристроєм» увімкнено / вимкнено, системні
// ============================================================

static void dispatchInstant(const char* src, uint8_t kind, WebhookVars& vars)
{
    bool night = isNightHours();
    for (uint8_t s = 0; s < NOTIFY_MAX; s++)
    {
        const Notif& n = gN[s];
        if (!n.used || !hasSrc(n, src)) continue;
        if ((kind == K_OFF || kind == K_NORMAL) && !n.normal) continue;
        if (night && !n.night) continue;
        sendNotif(n, kind, vars);
    }
}

void notifySystem(const char* src, bool alert, const char* name, const String& text)
{
    if (!gN) return;
    WebhookVars vars;
    vars.name = name ? name : "";
    vars.text = text.c_str();
    vars.state = alert ? "alert" : "normal";
    vars.ts = unixNow();
    dispatchInstant(src, alert ? K_ALERT : K_NORMAL, vars);
}

struct DcWatch
{
    char app[SRC_BYTES];
    char name[NAME_BYTES];
    uint32_t key;
    int8_t last;     // -1 — ще не прочитано (перше значення — без події)
};

static std::vector<DcWatch> gDc;
static bool gDcDirty = true;

void notifyAppsChanged() { gDcDirty = true; gReload = true; }

static void reloadDc()
{
    gDcDirty = false;
    std::vector<DcWatch> prev;
    prev.swap(gDc);

    StaticJsonDocument<128> filter;
    filter["id"] = true;
    filter["typeId"] = true;
    filter["name"] = true;
    filter["controls"] = true;
    parseJsonArrayFromFile("/apps.json", "apps", [&](const String& s) {
        StaticJsonDocument<768> d;
        if (deserializeJson(d, s, DeserializationOption::Filter(filter))) return;
        if (strcmp(d["typeId"] | "", "device_control")) return;
        const char* id = d["id"] | "";
        bool used = false;
        for (uint8_t i = 0; i < NOTIFY_MAX && !used; i++) used = gN[i].used && hasSrc(gN[i], id);
        if (!used) return;
        JsonObject controls = d["controls"];
        if (controls.isNull() || !controls.size()) return;
        uint32_t key = (*controls.begin()).value().as<uint32_t>();
        if (!key) return;
        DcWatch w = {};
        strlcpy(w.app, id, sizeof(w.app));
        utf8Copy(w.name, sizeof(w.name), d["name"] | "");
        w.key = key;
        w.last = -1;
        for (auto& p : prev) if (!strcmp(p.app, w.app) && p.key == w.key) w.last = p.last;
        gDc.push_back(w);
    });
}

static void dcTick()
{
    static uint32_t last = 0;
    if (millis() - last < 2000) return;
    last = millis();
    if (gDcDirty) reloadDc();
    for (auto& w : gDc)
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
        vars.ts = unixNow();
        dispatchInstant(w.app, s ? K_ON : K_OFF, vars);
    }
}

// ============================================================
// Запити сторінки до головного циклу (задача AsyncTCP лише кладе, loop забирає)
// ============================================================

struct PendTest
{
    volatile bool ready;
    Notif n;          // чернетка сповіщення (або один канал)
};
static PendTest* gTest = nullptr;

struct ViberCheck
{
    volatile uint8_t state;   // 0 — не було, 1 — чекає, 2 — готово, 3 — помилка
    char token[TOKEN_BYTES];
    char hook[WH_URL_MAX + 1];
    char name[NAME_BYTES];
    char from[NAME_BYTES];
    int subs;
    char err[96];
};
static ViberCheck* gVb = nullptr;

static volatile uint32_t gAckId = 0;
static volatile bool gAckAll = false;
static volatile uint32_t gClearMask = 0;

static void takeRequests()
{
    if (gTest && gTest->ready)
    {
        WebhookVars vars;
        vars.name = gTest->n.name;
        vars.ts = unixNow();
        sendNotif(gTest->n, K_TEST, vars);
        gTest->ready = false;
    }
    if (gAckAll || gAckId)
    {
        for (auto& e : gEv)
            if (gAckAll || e.id == gAckId) e.flags |= EV_ACKED;
        gAckAll = false;
        gAckId = 0;
        persistEvents();
    }
    if (gClearMask)
    {
        uint32_t m = gClearMask;
        gClearMask = 0;
        for (auto& e : gEv) { e.sent &= ~m; e.silent &= ~m; }
        persistEvents();
    }
}

// Перевірка токена Viber: вебхук на адресу «Світло — Viber» і суперадмін каналу (від нього пишемо)
static void viberCheckProcess()
{
    if (!gVb || gVb->state != 1) return;
    if (wifiClientBusy || isAudioRunning() || WiFi.status() != WL_CONNECTED || !heapOkForSsl()) return;

    char* buf = (char*)psCalloc(1, 6144);
    if (!buf) return;
    Req r;
    r.host = "chatapi.viber.com";
    r.ctype = "application/json";
    r.header = String("X-Viber-Auth-Token: ") + gVb->token;
    gVb->err[0] = 0;

    wifiClientBusy = true;
    int code = 200;
    if (gVb->hook[0])
    {
        PsJson b(1024);
        b["url"] = gVb->hook;
        b["auth_token"] = gVb->token;
        b.createNestedArray("event_types");
        r.path = "/pa/set_webhook";
        serializeJson(b, r.body);
        code = httpDo(r, buf, 512);
        if (code == 200 && !strstr(buf, "\"status\":0"))
        {
            PsJson j(1024);
            deserializeJson(j, buf);
            snprintf(gVb->err, sizeof(gVb->err), "webhook: %s", j["status_message"] | "error");
            code = -5;
        }
    }
    if (codeOk(code))
    {
        PsJson b(256);
        b["auth_token"] = gVb->token;
        r.path = "/pa/get_account_info";
        r.body = String();
        serializeJson(b, r.body);
        code = httpDo(r, buf, 6144);
    }
    wifiClientBusy = false;
    r = Req();

    if (code == 200 && !gVb->err[0])
    {
        PsJson j(8192);
        if (deserializeJson(j, buf) || (j["status"] | -1) != 0)
            snprintf(gVb->err, sizeof(gVb->err), "%s", j["status_message"] | "bad answer");
        else
        {
            utf8Copy(gVb->name, sizeof(gVb->name), j["name"] | "");
            gVb->subs = j["subscribers_count"] | 0;
            gVb->from[0] = 0;
            for (JsonObject m : j["members"].as<JsonArray>())
                if (!strcmp(m["role"] | "", "superadmin")) { strlcpy(gVb->from, m["id"] | "", sizeof(gVb->from)); break; }
            if (!gVb->from[0]) strlcpy(gVb->err, "no superadmin", sizeof(gVb->err));
        }
    }
    else if (!gVb->err[0])
        snprintf(gVb->err, sizeof(gVb->err), code > 0 ? "HTTP %d" : "no_connection", code);
    memset(gVb->token, 0, sizeof(gVb->token));
    gVb->state = gVb->err[0] ? 3 : 2;
    free(buf);
    debugLog(LOG_TG, "Перевірка Viber: %s", gVb->err[0] ? gVb->err : gVb->name);
}

// ============================================================
// Знімок тривог для сторінки (будує loop, віддає AsyncTCP)
// ============================================================

static char* gSnap = nullptr;
#define SNAP_BYTES 8192

static void buildSnapshot()
{
    if (!gEvChanged) return;
    gEvChanged = false;
    PsJson d(12288);
    JsonArray a = d.to<JsonArray>();
    int active = 0;
    for (auto& e : gEv)
    {
        if (!(e.flags & EV_ALERT)) continue;
        active++;
        JsonObject o = a.createNestedObject();
        o["id"] = e.id;
        o["app"] = e.app;
        o["name"] = e.name;
        o["since"] = e.since;
        o["first"] = e.first;
        o["acked"] = (bool)(e.flags & EV_ACKED);
        o["silent"] = e.silent != 0;
        uint16_t rep = 0;
        JsonArray ns = o.createNestedArray("notifs");
        for (uint8_t s = 0; s < NOTIFY_MAX; s++)
        {
            if (!gN[s].used || !hasSrc(gN[s], e.app)) continue;
            ns.add(s);
            if ((e.sent & (1UL << s)) && gN[s].rep && (!rep || gN[s].rep < rep)) rep = gN[s].rep;
        }
        o["rep"] = rep;
    }
    gActive = active;
    xSemaphoreTake(gMx, portMAX_DELAY);
    serializeJson(d, gSnap, SNAP_BYTES);
    xSemaphoreGive(gMx);
}

int notifyActiveCount() { return gActive; }

// ============================================================
// Старт і цикл
// ============================================================

void notifyInit()
{
    gCh = (Chan*)psCalloc(CHANNEL_MAX, sizeof(Chan));
    gN = (Notif*)psCalloc(NOTIFY_MAX, sizeof(Notif));
    gLog = (LogE*)psCalloc(NOTIFY_LOG_MAX, sizeof(LogE));
    gTest = (PendTest*)psCalloc(1, sizeof(PendTest));
    gVb = (ViberCheck*)psCalloc(1, sizeof(ViberCheck));
    gSnap = (char*)psCalloc(1, SNAP_BYTES);
    gMx = xSemaphoreCreateMutex();
    if (gSnap) strcpy(gSnap, "[]");

    loadChannels();
    loadNotifs();
    gReload = false;
    restoreEvents();
    persistEvents();
}

void notifyProcess()
{
    if (!gN) return;
    if (gReload)
    {
        gReload = false;
        loadChannels();
        loadNotifs();
        gDcDirty = true;
        gEvChanged = true;
    }
    takeRequests();
    endGrace();
    morningCheck();
    eventsPass();
    repeatsTick();
    dcTick();
    viberCheckProcess();
    deliver();
    buildSnapshot();
}

// ============================================================
// API
// ============================================================

// Тіло POST шматками → один буфер (malloc: вебсервер звільняє _tempObject через free())
static const char* collectBody(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total, size_t max)
{
    if (total > max) return nullptr;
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

static void sendErr(AsyncWebServerRequest* r, int code, const char* err)
{
    r->send(code, "application/json", String("{\"error\":\"") + err + "\"}");
}

#define BODY_MAX 12288

// Файл → відповідь як є (невеликі JSON-файли під замком)
static void sendFileJson(AsyncWebServerRequest* request, const char* path, const char* empty)
{
    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }
    File f = LittleFS.open(path, "r");
    if (!f) { request->send(200, "application/json", empty); return; }
    AsyncResponseStream* out = request->beginResponseStream("application/json");
    uint8_t buf[512];
    size_t n;
    while ((n = f.read(buf, sizeof(buf))) > 0) out->write(buf, n);
    f.close();
    request->send(out);
}

// Переписати /notifications.json: fn(об'єкт) → 0 — лишити, 1 — прибрати, 2 — змінено (записати d);
// add — новий об'єкт у кінець (або nullptr)
static bool rewriteNotifs(std::function<int(JsonObject)> fn, JsonObject add)
{
    String tmp = String(NOTIFY_FILE) + ".tmp";
    File out = LittleFS.open(tmp, FILE_WRITE);
    if (!out) return false;
    out.print("{\"notifs\":[");
    bool first = true;
    bool readOk = !LittleFS.exists(NOTIFY_FILE) ||
        parseJsonArrayFromFile(NOTIFY_FILE, "notifs", [&](const String& s) {
            PsJson d(8192);
            if (deserializeJson(d, s)) { sdCopyRawObject(out, s, first); return; }
            int r = fn(d.as<JsonObject>());
            if (r == 1) return;
            if (r == 0) { sdCopyRawObject(out, s, first); return; }
            if (!first) out.print(",");
            first = false;
            serializeJson(d, out);
        });
    if (!add.isNull())
    {
        if (!first) out.print(",");
        serializeJson(add, out);
    }
    out.print("]}");
    out.close();
    return sdReplaceFile(tmp.c_str(), NOTIFY_FILE, readOk);
}

// Сповіщення зі сторінки → канонічний об'єкт; nullptr — усе гаразд, інакше помилка
static const char* normNotif(JsonObject b, JsonObject o)
{
    const char* name = b["name"] | "";
    if (!*name) return "name required";
    if (utf8Len(name) > 60) return "name too long";
    o["name"] = name;
    JsonArray src = o.createNestedArray("src");
    for (JsonVariant v : b["src"].as<JsonArray>())
    {
        const char* s = v | "";
        if (!*s || strlen(s) >= SRC_BYTES) continue;
        if (src.size() >= NOTIFY_SRC_MAX) return "too many sources";
        src.add(s);
    }
    JsonArray ch = o.createNestedArray("ch");
    for (JsonVariant v : b["ch"].as<JsonArray>())
    {
        const char* s = v | "";
        if (!*s || strlen(s) >= CHID_BYTES) continue;
        if (ch.size() >= CHANNEL_MAX) return "too many channels";
        ch.add(s);
    }
    for (const char* k : { "at", "nt", "vt" })
    {
        const char* t = b[k] | "";
        if (utf8Len(t) > NOTIFY_TEXT_CHARS) return "text too long";
        o[k] = t;
    }
    for (const char* k : { "aw", "nw" })
    {
        // лише файл зі звуків (/audio/*.wav) або порожньо — інше в списку сторінки не вибереш
        String p = b[k] | "";
        if (p.length() >= PATH_BYTES) return "path too long";
        if (p.length() && (!p.startsWith("/audio/") || !p.endsWith(".wav") || p.indexOf("..") >= 0)) p = "";
        o[k] = p;
    }
    o["normal"] = b["normal"] | true;
    o["night"] = b["night"] | false;
    o["morning"] = b["morning"] | false;
    int rep = b["rep"] | 0;
    o["rep"] = rep >= 1 && rep <= 1440 ? rep : 0;
    return nullptr;
}

static void handleNotifSave(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, BODY_MAX);
    if (!buf) { if (total > BODY_MAX && index == 0) sendErr(request, 413, "too large"); return; }
    PsJson b(16384);
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }

    PsJson o(16384);
    JsonObject obj = o.to<JsonObject>();
    const char* err = normNotif(b.as<JsonObject>(), obj);
    if (err) { sendErr(request, 400, err); return; }

    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }

    // занятість slot
    uint32_t used = 0;
    int count = 0;
    if (LittleFS.exists(NOTIFY_FILE))
        parseJsonArrayFromFile(NOTIFY_FILE, "notifs", [&](const String& s) {
            StaticJsonDocument<64> f;
            f["slot"] = true;
            StaticJsonDocument<96> d;
            if (deserializeJson(d, s, DeserializationOption::Filter(f))) return;
            int sl = d["slot"] | -1;
            if (sl >= 0 && sl < NOTIFY_MAX) { used |= 1UL << sl; count++; }
        });
    int slot = b["slot"] | -1;
    bool replace = slot >= 0 && slot < NOTIFY_MAX && (used & (1UL << slot));
    if (!replace)
    {
        if (count >= NOTIFY_MAX) { sendErr(request, 507, "too many notifications"); return; }
        slot = 0;
        while (slot < NOTIFY_MAX && (used & (1UL << slot))) slot++;
    }
    obj["slot"] = slot;

    bool ok = rewriteNotifs([&](JsonObject d) { return (d["slot"] | -1) == slot ? 1 : 0; }, obj);
    if (!ok) { sendErr(request, 500, "save fail"); return; }
    gReload = true;
    debugLog(LOG_TG, "Сповіщення %d «%s»: збережено", slot, obj["name"].as<const char*>());
    request->send(200, "application/json", String("{\"status\":\"ok\",\"slot\":") + slot + "}");
}

static void handleNotifDel(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 1024);
    if (!buf) return;
    StaticJsonDocument<256> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    int slot = b["slot"] | -1;
    if (slot < 0 || slot >= NOTIFY_MAX) { sendErr(request, 400, "bad slot"); return; }
    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }
    if (!rewriteNotifs([&](JsonObject d) { return (d["slot"] | -1) == slot ? 1 : 0; }, JsonObject()))
    { sendErr(request, 500, "save fail"); return; }
    gClearMask |= 1UL << slot;
    gReload = true;
    request->send(200, "application/json", "{\"status\":\"ok\"}");
}

// Застосунок видаляють: mode "all" — сповіщення, де він єдине джерело, прибрати, з решти — прибрати джерело
static void handleDropSrc(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 1024);
    if (!buf) return;
    StaticJsonDocument<256> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    String app = b["app"] | "";
    if (!app.length()) { sendErr(request, 400, "app required"); return; }
    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }
    uint32_t cleared = 0;
    bool ok = rewriteNotifs([&](JsonObject d) {
        JsonArray src = d["src"];
        int at = -1;
        for (size_t i = 0; i < src.size(); i++) if (app == (src[i] | "")) at = i;
        if (at < 0) return 0;
        if (src.size() == 1) { int sl = d["slot"] | -1; if (sl >= 0 && sl < NOTIFY_MAX) cleared |= 1UL << sl; return 1; }
        src.remove(at);
        return 2;
    }, JsonObject());
    if (!ok) { sendErr(request, 500, "save fail"); return; }
    gClearMask |= cleared;
    gReload = true;
    request->send(200, "application/json", "{\"status\":\"ok\"}");
}

static void handleNotifTest(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, BODY_MAX);
    if (!buf) { if (total > BODY_MAX && index == 0) sendErr(request, 413, "too large"); return; }
    PsJson b(16384);
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    if (!gTest || gTest->ready) { sendErr(request, 409, "busy"); return; }
    if (!strlen(b["name"] | "")) b["name"] = en() ? "Test" : "Перевірка";
    notifFromJson(b.as<JsonObject>(), gTest->n);
    if (!gTest->n.nch) { sendErr(request, 400, "no channels"); return; }
    gTest->ready = true;
    request->send(200, "application/json", "{\"status\":\"queued\"}");
}

static void handleAck(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 512);
    if (!buf) return;
    StaticJsonDocument<128> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    if (b["all"] | false) gAckAll = true;
    else gAckId = b["id"].as<uint32_t>();
    request->send(200, "application/json", "{\"status\":\"ok\"}");
}

// ---------- канали (під PIN: тут токени)

static void readKeys(PsJson& k)
{
    File f = LittleFS.open(CHANNEL_KEYS_FILE, "r");
    if (!f || deserializeJson(k, f)) k.to<JsonObject>();
    if (f) f.close();
}

static bool writeDoc(const char* path, const JsonDocument& d)
{
    String tmp = String(path) + ".tmp";
    File f = LittleFS.open(tmp, FILE_WRITE);
    if (!f) return false;
    serializeJson(d, f);
    f.close();
    return sdReplaceFile(tmp.c_str(), path);
}

static void handleChannels(AsyncWebServerRequest* request)
{
    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }
    PsJson k(4096);
    readKeys(k);
    PsJson out(24576);
    JsonArray a = out.createNestedArray("channels");
    if (LittleFS.exists(CHANNELS_FILE))
        parseJsonArrayFromFile(CHANNELS_FILE, "channels", [&](const String& s) {
            PsJson d(4096);
            if (deserializeJson(d, s)) return;
            JsonObject o = a.createNestedObject();
            for (JsonPair p : d.as<JsonObject>()) o[p.key()] = p.value();
            if (o.containsKey("url")) o["url"] = webhookMaskUrl(o["url"] | "");
            if (o.containsKey("header")) o["header"] = webhookMaskHeader(o["header"] | "");
            const char* id = d["id"] | "";
            if (strlen(k[id] | "")) o["token"] = WH_MASK;
            xSemaphoreTake(gMx, portMAX_DELAY);
            for (auto& st : gStat)
                if (!strcmp(st.id, id)) { o["code"] = st.code; o["ts"] = st.ts; }
            xSemaphoreGive(gMx);
        });
    String body;
    serializeJson(out, body);
    request->send(200, "application/json", body);
}

static void handleChannelSave(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 6144);
    if (!buf) { if (total > 6144 && index == 0) sendErr(request, 413, "too large"); return; }
    if (!checkUiAuth(request)) return;
    PsJson b(8192);
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }

    const char* type = b["type"] | "";
    uint8_t t = chTypeOf(type);
    if (!t) { sendErr(request, 400, "bad type"); return; }
    const char* name = b["name"] | "";
    if (!*name || utf8Len(name) > 60) { sendErr(request, 400, "bad name"); return; }

    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }

    // наявні канали
    PsJson cur(24576);
    JsonArray ca = cur.createNestedArray("channels");
    if (LittleFS.exists(CHANNELS_FILE))
        parseJsonArrayFromFile(CHANNELS_FILE, "channels", [&](const String& s) {
            PsJson d(4096);
            if (!deserializeJson(d, s)) ca.add(d.as<JsonObject>());
        });
    String id = b["id"] | "";
    JsonObject old;
    for (JsonObject c : ca) if (id.length() && id == (c["id"] | "")) old = c;
    if (old.isNull())
    {
        if (ca.size() >= CHANNEL_MAX) { sendErr(request, 507, "too many channels"); return; }
        for (int n = 1; n < 100; n++)
        {
            String cand = String("c") + n;
            bool busy = false;
            for (JsonObject c : ca) busy = busy || cand == (c["id"] | "");
            if (!busy) { id = cand; break; }
        }
    }

    PsJson nd(4096);
    JsonObject c = nd.to<JsonObject>();
    c["id"] = id;
    c["type"] = type;
    c["name"] = name;
    if (t == CH_TG) c["chat"] = b["chat"] | "";
    if (t == CH_VIBER) { c["from"] = b["from"] | ""; c["vname"] = b["vname"] | ""; c["hook"] = b["hook"] | ""; }
    if (t == CH_SOUND || t == CH_VOICE) c["host"] = b["host"] | "";
    if (t == CH_SOUND)
    {
        int vol = b["vol"] | -1;
        if (vol >= 0 && vol <= 100) c["vol"] = vol;
    }
    if (t == CH_HOOK)
    {
        String url = webhookUnmask(b["url"] | "", old.isNull() ? String() : String(old["url"] | ""), webhookMaskUrl);
        String hdr = webhookUnmask(b["header"] | "", old.isNull() ? String() : String(old["header"] | ""), webhookMaskHeader);
        String body = b["body"] | "";
        if (url.length() > WH_URL_MAX || body.length() > WH_BODY_MAX || hdr.length() > WH_HEADER_MAX) { sendErr(request, 400, "too long"); return; }
        if (!url.startsWith("http://") && !url.startsWith("https://")) { sendErr(request, 400, "url must start with http(s)://"); return; }
        c["url"] = url;
        c["method"] = strcmp(b["method"] | "POST", "GET") ? "POST" : "GET";
        const char* ct = b["ctype"] | "json";
        c["ctype"] = !strcmp(ct, "form") ? "form" : !strcmp(ct, "text") ? "text" : "json";
        c["body"] = body;
        if (hdr.length()) c["header"] = hdr;
    }

    // секрет: «•••» або порожньо — лишити збережений
    PsJson k(4096);
    readKeys(k);
    const char* tok = b["token"] | "";
    if (t == CH_TG || t == CH_VIBER)
    {
        if (*tok && strcmp(tok, WH_MASK))
        {
            if (strlen(tok) >= TOKEN_BYTES) { sendErr(request, 400, "token too long"); return; }
            k[id] = tok;
        }
    }
    else k.remove(id);

    PsJson outDoc(24576);
    JsonArray oa = outDoc.createNestedArray("channels");
    bool placed = false;
    for (JsonObject x : ca)
    {
        if (id == (x["id"] | "")) { oa.add(c); placed = true; }
        else oa.add(x);
    }
    if (!placed) oa.add(c);
    if (!writeDoc(CHANNELS_FILE, outDoc) || !writeDoc(CHANNEL_KEYS_FILE, k)) { sendErr(request, 500, "save fail"); return; }
    gReload = true;
    debugLog(LOG_TG, "Канал %s «%s»: збережено", id.c_str(), name);
    request->send(200, "application/json", String("{\"status\":\"ok\",\"id\":\"") + id + "\"}");
}

static void handleChannelDel(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 512);
    if (!buf) return;
    if (!checkUiAuth(request)) return;
    StaticJsonDocument<128> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    String id = b["id"] | "";
    SdLock lock(500);
    if (!lock) { sendErr(request, 503, "busy"); return; }
    PsJson outDoc(24576);
    JsonArray oa = outDoc.createNestedArray("channels");
    if (LittleFS.exists(CHANNELS_FILE))
        parseJsonArrayFromFile(CHANNELS_FILE, "channels", [&](const String& s) {
            PsJson d(4096);
            if (deserializeJson(d, s)) return;
            if (id != (d["id"] | "")) oa.add(d.as<JsonObject>());
        });
    PsJson k(4096);
    readKeys(k);
    k.remove(id);
    bool ok = writeDoc(CHANNELS_FILE, outDoc) && writeDoc(CHANNEL_KEYS_FILE, k) &&
        rewriteNotifs([&](JsonObject d) {
            JsonArray ch = d["ch"];
            for (size_t i = 0; i < ch.size(); i++)
                if (id == (ch[i] | "")) { ch.remove(i); return 2; }
            return 0;
        }, JsonObject());
    if (!ok) { sendErr(request, 500, "save fail"); return; }
    gReload = true;
    request->send(200, "application/json", "{\"status\":\"ok\"}");
}

static void handleChannelTest(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 512);
    if (!buf) return;
    StaticJsonDocument<256> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    const char* id = b["id"] | "";
    const char* name = b["name"] | "";
    if (!*id || strlen(id) >= CHID_BYTES) { sendErr(request, 400, "bad id"); return; }
    if (!gTest || gTest->ready) { sendErr(request, 409, "busy"); return; }
    Notif& n = gTest->n;
    memset(&n, 0, sizeof(n));
    n.used = true;
    utf8Copy(n.name, sizeof(n.name), *name ? name : id);
    strlcpy(n.ch[0], id, CHID_BYTES);
    n.nch = 1;
    snprintf(n.at, sizeof(n.at), en() ? "Channel «%s» works" : "Канал «%s» працює", n.name);
    strlcpy(n.aw, b["aw"] | "", sizeof(n.aw));
    gTest->ready = true;
    request->send(200, "application/json", "{\"status\":\"queued\"}");
}

static void handleViberCheck(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 2048);
    if (!buf) return;
    if (!checkUiAuth(request)) return;
    StaticJsonDocument<1024> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    if (!gVb || gVb->state == 1) { sendErr(request, 409, "busy"); return; }
    String tok = b["token"] | "";
    String id = b["id"] | "";
    if ((!tok.length() || tok == WH_MASK) && id.length())
    {
        SdLock lock(500);
        if (!lock) { sendErr(request, 503, "busy"); return; }
        PsJson k(4096);
        readKeys(k);
        tok = k[id.c_str()] | "";
    }
    const char* hook = b["hook"] | "";
    if (!tok.length() || tok.length() >= TOKEN_BYTES) { sendErr(request, 400, "token required"); return; }
    if (strlen(hook) > WH_URL_MAX) { sendErr(request, 400, "hook too long"); return; }
    strlcpy(gVb->token, tok.c_str(), sizeof(gVb->token));
    strlcpy(gVb->hook, hook, sizeof(gVb->hook));
    gVb->name[0] = gVb->from[0] = gVb->err[0] = 0;
    gVb->subs = 0;
    gVb->state = 1;
    request->send(200, "application/json", "{\"status\":\"queued\"}");
}

static void handleFindChat(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total)
{
    const char* buf = collectBody(request, data, len, index, total, 1024);
    if (!buf) return;
    if (!checkUiAuth(request)) return;
    StaticJsonDocument<512> b;
    if (deserializeJson(b, buf)) { sendErr(request, 400, "bad json"); return; }
    String tok = b["token"] | "";
    String id = b["id"] | "";
    if ((!tok.length() || tok == WH_MASK) && id.length())
    {
        SdLock lock(500);
        if (!lock) { sendErr(request, 503, "busy"); return; }
        PsJson k(4096);
        readKeys(k);
        tok = k[id.c_str()] | "";
    }
    if (!tok.length()) { sendErr(request, 400, "token required"); return; }
    telegramFindStart(tok);
    request->send(200, "application/json", "{\"status\":\"queued\"}");
}

void setupNotifyApi()
{
    // Конкретніші шляхи — першими (зіставлення за префіксом)
    server.on("/api/notify/list", HTTP_GET, [](AsyncWebServerRequest* r) {
        sendFileJson(r, NOTIFY_FILE, "{\"notifs\":[]}");
    });
    server.on("/api/notify/active", HTTP_GET, [](AsyncWebServerRequest* r) {
        xSemaphoreTake(gMx, portMAX_DELAY);
        String s = gSnap ? gSnap : "[]";
        xSemaphoreGive(gMx);
        r->send(200, "application/json", s);
    });
    server.on("/api/notify/log", HTTP_GET, [](AsyncWebServerRequest* r) {
        PsJson d(12288);
        JsonArray a = d.to<JsonArray>();
        xSemaphoreTake(gMx, portMAX_DELAY);
        for (uint8_t i = 0; i < gLogCount; i++)
        {
            const LogE& e = gLog[(gLogHead + NOTIFY_LOG_MAX - 1 - i) % NOTIFY_LOG_MAX];
            JsonObject o = a.createNestedObject();
            o["t"] = e.ts;
            o["n"] = e.notif;
            o["c"] = e.ch;
            o["r"] = e.code;
            o["k"] = e.kind;
            o["a"] = e.tries;
        }
        xSemaphoreGive(gMx);
        String s;
        serializeJson(d, s);
        r->send(200, "application/json", s);
    });
    server.on("/api/notify/channels", HTTP_GET, handleChannels);
    server.on("/api/notify/viber", HTTP_GET, [](AsyncWebServerRequest* r) {
        static const char* const ST[] = { "idle", "wait", "done", "error" };
        StaticJsonDocument<384> d;
        uint8_t st = gVb ? gVb->state : 0;
        d["state"] = ST[st < 4 ? st : 0];
        if (gVb && st == 2) { d["name"] = gVb->name; d["from"] = gVb->from; d["subs"] = gVb->subs; }
        if (gVb && st == 3) d["error"] = gVb->err;
        String s;
        serializeJson(d, s);
        r->send(200, "application/json", s);
    });

    // відповідь дає обробник тіла; без тіла — 400
    auto noop = [](AsyncWebServerRequest* r) { if (!r->contentLength()) sendErr(r, 400, "body required"); };
    server.on("/api/notify/save", HTTP_POST, noop, NULL, handleNotifSave);
    server.on("/api/notify/del", HTTP_POST, noop, NULL, handleNotifDel);
    server.on("/api/notify/dropsrc", HTTP_POST, noop, NULL, handleDropSrc);
    server.on("/api/notify/test", HTTP_POST, noop, NULL, handleNotifTest);
    server.on("/api/notify/ack", HTTP_POST, noop, NULL, handleAck);
    server.on("/api/notify/channel/save", HTTP_POST, noop, NULL, handleChannelSave);
    server.on("/api/notify/channel/del", HTTP_POST, noop, NULL, handleChannelDel);
    server.on("/api/notify/channel/test", HTTP_POST, noop, NULL, handleChannelTest);
    server.on("/api/notify/viber", HTTP_POST, noop, NULL, handleViberCheck);
    server.on("/api/notify/findchat", HTTP_POST, noop, NULL, handleFindChat);
}
