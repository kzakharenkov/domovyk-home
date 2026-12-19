// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <WiFi.h>
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "heap_guard.h"
#include "sd_manager.h"
#include "time_manager.h"
#include "opermodes.h"
#include "notification.h"
#include "version.h"
#include "measurement.h"
#include "web.h"
#include "audio_notify.h"
#include "remote_audio.h"
#include "data.h"   // uiLang
#include "debug_log.h"
#include "securityApi.h"
#include "cloudsync.h"
#include "webhook.h"
#include <ESP_SSLClient.h> 
#include <WiFiClient.h>

extern ESP_SSLClient ssl_client;
extern WiFiClient basic_client;
#define tgClient ssl_client

TgMessage tgQueue[TG_QUEUE_SIZE];
uint8_t tgHead = 0;
uint8_t tgTail = 0;
uint8_t tgCount = 0;

unsigned long tgLastSend = 0;

// ============================================================
// RTC: стан сповіщень і черга TG між рестартами
// ============================================================

constexpr uint32_t NOTIFY_RTC_MAGIC = 0x4E544632;  // "NTF2": прапорці 16-бітні (вебхук)
constexpr uint32_t TG_RTC_MAGIC     = 0x54475131;  // "TGQ1"

struct RtcNotifyEvents
{
    uint32_t magic;
    uint8_t  count;
    uint8_t  pad[3];
    uint32_t id[NOTIFY_RTC_EVENTS];
    uint16_t flags[NOTIFY_RTC_EVENTS];
    uint32_t crc;
};

struct RtcTgQueue
{
    uint32_t magic;
    uint8_t  count;
    uint8_t  pad[3];
    char     text[TG_QUEUE_SIZE][TG_RTC_TEXT_LEN];
    uint32_t crc;
};

static RTC_NOINIT_ATTR RtcNotifyEvents rtcEvents;
static RTC_NOINIT_ATTR RtcTgQueue      rtcTg;

static uint32_t notifyGraceEnd = 0;   // 0 — пільгового періоду немає

std::vector<NotificationEvent> notificationEvents;

static void persistEvents()
{
    uint8_t n = 0;

    for (auto& e : notificationEvents)
    {
        if (n >= NOTIFY_RTC_EVENTS) break;
        rtcEvents.id[n] = e.id;
        rtcEvents.flags[n] = e.flags & (NF_ALERT | NF_TEXT_SENT | NF_AUDIO_SENT | NF_SILENT | NF_HOOK_SENT);
        n++;
    }

    rtcEvents.magic = NOTIFY_RTC_MAGIC;
    rtcEvents.count = n;
    rtcEvents.crc = rtcCrc32(&rtcEvents, offsetof(RtcNotifyEvents, crc));
}

static void persistTgQueue()
{
    for (uint8_t i = 0; i < tgCount; i++)
    {
        const String& t = tgQueue[(tgHead + i) % TG_QUEUE_SIZE].text;
        strlcpy(rtcTg.text[i], t.c_str(), TG_RTC_TEXT_LEN);
    }

    rtcTg.magic = TG_RTC_MAGIC;
    rtcTg.count = tgCount;
    rtcTg.crc = rtcCrc32(&rtcTg, offsetof(RtcTgQueue, crc));
}

static void restoreNotifications()
{
    bool keep = esp_reset_reason() != ESP_RST_POWERON;

    uint8_t events = 0;
    uint8_t texts = 0;

    if (keep &&
        rtcEvents.magic == NOTIFY_RTC_MAGIC &&
        rtcEvents.count <= NOTIFY_RTC_EVENTS &&
        rtcEvents.crc == rtcCrc32(&rtcEvents, offsetof(RtcNotifyEvents, crc)))
    {
        for (uint8_t i = 0; i < rtcEvents.count; i++)
        {
            NotificationEvent ev;
            ev.id = rtcEvents.id[i];
            ev.flags = rtcEvents.flags[i] | NF_RESTORED;
            notificationEvents.push_back(ev);
        }
        events = rtcEvents.count;
    }

    if (keep &&
        rtcTg.magic == TG_RTC_MAGIC &&
        rtcTg.count <= TG_QUEUE_SIZE &&
        rtcTg.crc == rtcCrc32(&rtcTg, offsetof(RtcTgQueue, crc)))
    {
        for (uint8_t i = 0; i < rtcTg.count; i++)
        {
            rtcTg.text[i][TG_RTC_TEXT_LEN - 1] = 0;
            tgQueue[tgTail].text = rtcTg.text[i];
            tgTail = (tgTail + 1) % TG_QUEUE_SIZE;
            tgCount++;
        }
        texts = rtcTg.count;
    }

    if (events)
        notifyGraceEnd = (millis() + NOTIFY_GRACE_MS) | 1;

    persistEvents();
    persistTgQueue();

    if (events || texts)
        debugLog(LOG_CORE, "Після рестарту відновлено: тривог=%u, повідомлень TG=%u",
                 events, texts);
}

// Після пільгового періоду: відновлені тривоги, яких жоден застосунок не
// оновив (застосунок видалено), прибираємо без повідомлень
static void endNotifyGrace()
{
    if (!notifyGraceEnd || (int32_t)(millis() - notifyGraceEnd) < 0)
        return;

    notifyGraceEnd = 0;

    for (size_t i = 0; i < notificationEvents.size(); )
    {
        NotificationEvent& e = notificationEvents[i];

        if ((e.flags & NF_RESTORED) && !(e.flags & NF_SEEN))
        {
            notificationEvents.erase(notificationEvents.begin() + i);
            continue;
        }

        e.flags &= ~NF_RESTORED;
        ++i;
    }

    persistEvents();
}

void initNotifications() {
  tgClient.setClient(&basic_client);
  tgClient.setInsecure();
  tgClient.setBufferSizes(3072 /* rx */, 1024 /* tx */);

  restoreNotifications();

  // тихий рестарт через фрагментацію heap — без повідомлення
  if (heapGuardSilentBoot())
    return;

  // Два системні повідомлення — обома мовами в прошивці (кілька сотень байтів); решта текстів —
  // у словниках сторінок (WebPages/i18n/, у флеші — /web/i18n/)
  const bool en = !strcmp(uiLang, "en");
  String msg = String(en ? "♻ Controller restarted " : "♻Веб сервер перезапущено ") + FW_VERSION + " " + FW_BUILD_DATE +
               " · http://" + mdnsHostname + ".local";   // адреса: при кількох контролерах — domovyk-2…

  if (heapGuardRepeatCount() > 1)
    msg += en
      ? String("\n⚠ Reason: memory fragmentation, restart #") + heapGuardRepeatCount() + " in 6 h, looks like a leak"
      : String("\n⚠ Причина: фрагментація пам'яті, ") + heapGuardRepeatCount() + "-й рестарт за 6 год — схоже на витік";

  tgEnqueue(msg);
}





// ============================================================
// FIND EVENT
// ============================================================

NotificationEvent* findNotificationEvent(uint32_t id)
{
    for (auto& e : notificationEvents)
    {
        if (e.id == id)
            return &e;
    }

    return nullptr;
}

// ============================================================
// UPDATE NOTIFICATION
// ============================================================
//
// Викликається із apps:
//
// updateNotification(ALERT_ID, condition);
//
// condition=true  -> alarm active
// condition=false -> normal state
//
// ============================================================

void updateNotification(uint32_t id, bool condition)
{
    NotificationEvent* e =
        findNotificationEvent(id);

    // ========================================================
    // CREATE NEW EVENT
    // ========================================================

    if (!e)
    {
        // нормальний стан без alarm
        // нам не потрібен
        if (!condition)
            return;

        NotificationEvent ev;

        ev.id = id;
        ev.flags = NF_ALERT | NF_SEEN;

        notificationEvents.push_back(ev);
        persistEvents();

        return;
    }

    // ========================================================
    // UPDATE EXISTING
    // ========================================================

    e->flags |= NF_SEEN;

    // стан змінився — обробити одразу, не чекаючи відкладеного повтору
    if (condition != (bool)(e->flags & NF_ALERT))
        e->retryAt = 0;

    if (condition)
    {
        e->flags |= NF_ALERT;
        e->flags &= ~NF_RESTORED;
    }
    else if (e->flags & NF_RESTORED)
    {
        // пільговий період після рестарту: дані ще можуть бути не свіжими
    }
    else
    {
        e->flags &= ~NF_ALERT;
    }

    persistEvents();
}

// ============================================================
// PROCESS NOTIFICATIONS
// ============================================================

// Текст сповіщення в Telegram: порожній — не надсилати (лише звук або нічого). Підстановки —
// як у вебхуку: {name} — назва застосунку, {v1}…{v4} — значення умов «Контролю значення»
static void notifyText(const char* text, const WebhookVars& vars)
{
    if (!text || !text[0]) return;

    tgEnqueue(webhookExpand(text, vars, 0));
}

// Значення входів умов застосунку (conds[].key, src "ctrl" — стан виходу) для {v1}…{v4}
static void condValues(JsonArray conds, WebhookVars& vars)
{
    uint8_t i = 0;
    for (JsonObject c : conds)
    {
        if (i >= WH_VARS) break;
        uint32_t key = c["key"] | 0u;
        bool ok = false;
        if (key)
        {
            if (!strcmp(c["src"] | "", "ctrl"))
            {
                int s;
                ok = getControlValue(key, s);
                vars.v[i] = s;
            }
            else ok = getValue(key, vars.v[i]);
        }
        if (ok) vars.vok |= 1 << i;
        i++;
    }
}

// Подія для вебхука: збираємо під час проходу apps.json, надсилаємо після нього
// (вебхук читає свій файл — не всередині читання іншого)
struct HookEvent
{
    String app, name, text;
    bool alert;
    WebhookVars vars;
};

// «Контроль значення» після рестарту: тривога, що висіла до нього, — без повторної затримки
bool notificationAlertActive(uint32_t id)
{
    NotificationEvent* e = findNotificationEvent(id);
    return e && (e->flags & NF_ALERT);
}

// Подію прибрати мовчки — без тексту й звуку нормалізації (провітрювання скасували вручну)
void dropNotification(uint32_t id)
{
    for (size_t i = 0; i < notificationEvents.size(); ++i)
    {
        if (notificationEvents[i].id != id) continue;

        notificationEvents.erase(notificationEvents.begin() + i);
        persistEvents();
        return;
    }
}

// Звук сповіщення — там, де вибрано в застосунку (з 1.1.109): цей контролер (here, типово так)
// та інші контролери (remote — їхні імена mDNS). Клавдія говорить сама — за прапорцем say у /api/apps/status.
static void playAlertSound(JsonObject a, const char* path)
{
    if (!path || !*path) return;
    if (a["here"] | true) audioEnqueue(path);
    for (JsonVariant h : a["remote"].as<JsonArray>())
        remoteAudioSend(h | "", path);
}

void processNotifications()
{
    endNotifyGrace();

    if (notificationEvents.empty())
        return;

    // ====================================================
    // ЧИ Є ЩО РОБИТИ
    // ====================================================
    // apps.json читаємо лише на переходах (нова тривога, повернення в норму),
    // а не на кожному проході loop(), поки тривога висить годинами (BUG-18).
    // Те, що не вдалося обробити (тривоги немає в конфігу), —
    // повтор не частіше NOTIFY_RETRY_MS.

    uint32_t now = millis();
    bool any = false;

    for (auto& e : notificationEvents)
    {
        bool active = e.flags & NF_ALERT;
        bool needed = active
            ? (!(e.flags & NF_SILENT) && (!(e.flags & NF_TEXT_SENT) || !(e.flags & NF_AUDIO_SENT))) ||
              !(e.flags & NF_HOOK_SENT)
            : true;

        if (!needed) continue;
        if (e.retryAt && (int32_t)(now - e.retryAt) < 0) continue;

        e.flags |= NF_PENDING;
        any = true;
    }

    if (!any)
        return;

    // ====================================================
    // ОДИН ПРОХІД apps.json ДЛЯ ВСІХ ПОДІЙ
    // ====================================================

    StaticJsonDocument<160> filter;
    filter["alert"] = true;
    filter["name"] = true;   // {name} у текстах
    filter["id"] = true;     // вебхук застосунку
    filter["conds"][0]["key"] = true;   // {v1}…{v4}
    filter["conds"][0]["src"] = true;

    std::vector<HookEvent> hooks;

parseJsonArrayFromFile(
    "/apps.json",
    "apps",
    [&](const String& objJson)
{
    StaticJsonDocument<1536> doc;

    if (deserializeJson(doc, objJson, DeserializationOption::Filter(filter)))
        return;

    JsonObject a = doc["alert"];

    if (a.isNull())
        return;

    uint32_t alertId =
        a["id"].as<uint32_t>() | 0;

    NotificationEvent* e = findNotificationEvent(alertId);

    if (!e || !(e->flags & NF_PENDING))
        return;

    if (doc.overflowed())
        debugLog(LOG_CORE, "Тривога %u: текст не вмістився в документ", alertId);

    WebhookVars vars;
    vars.name = doc["name"] | "";
    condValues(doc["conds"], vars);

    // ============================================
    // ВЕБХУК — до нічного фільтра: шле й уночі (ніч вирішує приймач, {night})
    // ============================================

    bool hookAlert = (e->flags & NF_ALERT) && !(e->flags & NF_HOOK_SENT);
    bool hookNormal = !(e->flags & NF_ALERT) && (e->flags & NF_HOOK_SENT);
    if (hookAlert || hookNormal)
    {
        HookEvent h;
        h.app = doc["id"] | "";
        h.name = vars.name;
        h.text = webhookExpand(hookAlert ? (a["alertText"] | "") : (a["normalText"] | ""), vars, 0);
        h.alert = hookAlert;
        h.vars = vars;
        hooks.push_back(h);
        if (hookAlert) e->flags |= NF_HOOK_SENT;
    }

    // ============================================
    // NIGHT FILTER
    // ============================================

    bool night =
        a["night"] | true;

    // Уночі сповіщення вимкнене — не відкладаємо на ранок (уранці воно вже ні до чого): тривога позначається
    // «мовчазною» й не надсилається, доки не мине; повернення в норму вночі — без повідомлення
    if (isNightHours() && !night)
    {
        e->flags &= ~NF_PENDING;
        if (e->flags & NF_ALERT)
        {
            if (!(e->flags & (NF_TEXT_SENT | NF_AUDIO_SENT)))
            {
                e->flags |= NF_SILENT;
                persistEvents();
            }
        }
        else
        {
            e->flags |= NF_REMOVE;
        }
        return;
    }

    e->flags &= ~NF_PENDING;

    // ============================================
    // ALERT ACTIVE
    // ============================================

    if (e->flags & NF_ALERT)
    {
        if (!(e->flags & NF_TEXT_SENT))
        {
            notifyText(a["alertText"] | "Alert", vars);

            e->flags |= NF_TEXT_SENT;
        }

        if (!(e->flags & NF_AUDIO_SENT))
        {
            playAlertSound(a, a["alertAudio"] | "");

            e->flags |= NF_AUDIO_SENT;
        }
    }

    // ============================================
    // NORMAL STATE
    // ============================================

    else
    {
        if (e->flags & NF_TEXT_SENT)
        {
            notifyText(a["normalText"] | "Normal", vars);
        }

        if (e->flags & NF_AUDIO_SENT)
        {
            playAlertSound(a, a["normalAudio"] | "");
        }

        e->flags |= NF_REMOVE;
    }
});

    // ====================================================
    // REMOVE / RETRY
    // ====================================================

    for (size_t i = 0; i < notificationEvents.size(); )
    {
        NotificationEvent& e = notificationEvents[i];

        if (e.flags & NF_REMOVE)
        {
            notificationEvents.erase(
                notificationEvents.begin() + i);
            continue;
        }

        if (e.flags & NF_PENDING)
        {
            e.flags &= ~NF_PENDING;
            e.retryAt = (now + NOTIFY_RETRY_MS) | 1;
        }
        else
        {
            e.retryAt = 0;
        }

        ++i;
    }

    persistEvents();

    // ====================================================
    // ВЕБХУКИ ПОДІЙ ЦЬОГО ПРОХОДУ
    // ====================================================

    uint32_t ts = isTimeValid() ? (uint32_t)time(nullptr) : 0;
    for (auto& h : hooks)
    {
        h.vars.name = h.name.c_str();
        h.vars.text = h.text.c_str();
        h.vars.state = h.alert ? "alert" : "normal";
        h.vars.ts = ts;
        webhookFire(h.app.c_str(), h.vars);
    }
}


bool tgEnqueue(const String& text) {
  if (tgCount >= TG_QUEUE_SIZE) {
    debugLog(LOG_TG, "Queue full, drop message");
    return false;
  }

  tgQueue[tgTail].text = text;
  tgTail = (tgTail + 1) % TG_QUEUE_SIZE;
  tgCount++;
  persistTgQueue();

  debugLog(LOG_TG, "Enqueued %s", text.c_str());

  return true;
}

bool isTelegramBusy()
{
  return tgCount != 0;
}

// Аудіо поступається Telegram лише тоді, коли той справді може відправити.
// Інакше при фрагментованому heap черга TG стоїть і блокує звук назавжди.
bool telegramCanSend()
{
  return tgCount != 0 &&
         WiFi.status() == WL_CONNECTED &&
         heapOkForSsl();
}


// ============================================================
// Пошук chat id (кнопка «Знайти чат» на settings.html) — без хмари
// Користувач пише боту /start і натискає кнопку: один запит getUpdates на вимогу, з головного
// циклу тим самим TLS-клієнтом, що й надсилання (лише коли вистачає пам'яті). Без offset —
// оновлення не «з'їдаються», майстер хмари «Знайти чати» бачить їх так само.
// Відповідь розбираємо вручну: ID груп — 13 цифр, ArduinoJson 6.17 без long long їх спотворить
// ============================================================

#define TG_FIND_MAX     5      // скільки різних чатів показуємо
#define TG_FIND_BUF     4096   // скільки байтів відповіді читаємо (limit=8 оновлень уміщається)

struct TgFoundChat { char id[24]; char name[48]; };
static TgFoundChat tgFound[TG_FIND_MAX];
static uint8_t tgFoundCount = 0;
static uint8_t tgFindState = 0;     // 0 — не шукали, 1 — чекає черги, 2 — готово, 3 — помилка
static char tgFindError[96] = "";
static String tgFindToken;

void telegramFindStart(const String& token)
{
  tgFindToken = token.length() ? token : securityCfg.telegramToken;
  tgFoundCount = 0;
  tgFindError[0] = 0;
  if (tgFindToken.length()) tgFindState = 1;
  else { tgFindState = 3; strlcpy(tgFindError, "no_token", sizeof(tgFindError)); }
}

// Рядок JSON від лапки, що відкриває, → UTF-8 у dst (\uXXXX — лише BMP, решта escape — як є)
static void tgJsonString(const char* p, char* dst, size_t cap)
{
  size_t n = 0;
  if (*p == '"') p++;
  while (*p && *p != '"' && n + 4 < cap) {
    if (*p == '\\' && p[1] == 'u' && isxdigit((uint8_t)p[2]) && isxdigit((uint8_t)p[3]) &&
        isxdigit((uint8_t)p[4]) && isxdigit((uint8_t)p[5])) {
      char hex[5] = { p[2], p[3], p[4], p[5], 0 };
      uint32_t c = strtoul(hex, nullptr, 16);
      if (c < 0x80) dst[n++] = (char)c;
      else if (c < 0x800) { dst[n++] = 0xC0 | (c >> 6); dst[n++] = 0x80 | (c & 0x3F); }
      else { dst[n++] = 0xE0 | (c >> 12); dst[n++] = 0x80 | ((c >> 6) & 0x3F); dst[n++] = 0x80 | (c & 0x3F); }
      p += 6;
    } else if (*p == '\\' && p[1]) { dst[n++] = p[1]; p += 2; }
    else dst[n++] = *p++;
  }
  dst[n] = 0;
}

// Значення поля "key" у межах [from, to): покажчик на значення або nullptr
static const char* tgField(const char* from, const char* to, const char* key)
{
  char pat[24];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char* p = strstr(from, pat);
  return (p && p < to) ? p + strlen(pat) : nullptr;
}

static void tgParseChats(const char* body)
{
  const char* p = body;
  while (tgFoundCount < TG_FIND_MAX && (p = strstr(p, "\"chat\":{")) != nullptr) {
    p += 8;
    const char* end = strchr(p, '}');   // об'єкт chat без вкладених об'єктів
    if (!end) break;                     // обрізано кінцем буфера
    const char* v = tgField(p, end, "id");
    if (v) {
      char id[24];
      size_t n = 0;
      while ((*v == '-' || isdigit((uint8_t)*v)) && n + 1 < sizeof(id)) id[n++] = *v++;
      id[n] = 0;
      bool dup = false;
      for (uint8_t i = 0; i < tgFoundCount; i++) if (!strcmp(tgFound[i].id, id)) dup = true;
      if (n && !dup) {
        TgFoundChat& c = tgFound[tgFoundCount++];
        strlcpy(c.id, id, sizeof(c.id));
        c.name[0] = 0;
        const char* t = tgField(p, end, "title");
        if (!t) t = tgField(p, end, "first_name");
        if (!t) t = tgField(p, end, "username");
        if (t) tgJsonString(t, c.name, sizeof(c.name));
      }
    }
    p = end;
  }
}

static void telegramFindProcess()
{
  if (tgFindState != 1) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (isAudioRunning()) return;
  if (!heapOkForSsl()) return;   // чекаємо пам'ять — сторінка показує «чекає»

  char* buf = (char*)malloc(TG_FIND_BUF + 1);
  if (!buf) return;

  wifiClientBusy = true;
  int code = 0;
  size_t len = 0;
  if (tgClient.connect("api.telegram.org", 443)) {
    // HTTP/1.0 — без chunked: тіло одним шматком до закриття з'єднання
    tgClient.print("GET /bot" + tgFindToken + "/getUpdates?limit=8&timeout=0 HTTP/1.0\r\n"
                   "Host: api.telegram.org\r\nConnection: close\r\n\r\n");
    String status = tgClient.readStringUntil('\n');            // HTTP/1.1 200 OK
    if (status.length() > 12) code = status.substring(9, 12).toInt();
    if (tgClient.find("\r\n\r\n")) {
      uint32_t t0 = millis();
      while (len < TG_FIND_BUF && millis() - t0 < 5000) {
        int a = tgClient.available();
        if (a > 0) len += tgClient.read((uint8_t*)buf + len, min((size_t)a, TG_FIND_BUF - len));
        else if (!tgClient.connected()) break;
        else delay(5);
      }
    }
    tgClient.stop();
  }
  wifiClientBusy = false;
  buf[len] = 0;
  tgFindToken = String();   // токен не тримаємо довше, ніж треба

  if (code == 200) {
    tgParseChats(buf);
    tgFindState = 2;
  } else {
    tgFindState = 3;
    const char* d = strstr(buf, "\"description\":");
    if (d) tgJsonString(d + 14, tgFindError, sizeof(tgFindError));
    else snprintf(tgFindError, sizeof(tgFindError), code ? "HTTP %d" : "no_connection", code);
  }
  free(buf);
  debugLog(LOG_TG, "Пошук чату: HTTP %d, чатів %u", code, tgFoundCount);
}

void telegramFindStatus(String& out)
{
  static const char* const ST[] = { "idle", "wait", "done", "error" };
  StaticJsonDocument<1024> d;
  d["state"] = ST[tgFindState];
  if (tgFindError[0]) d["error"] = tgFindError;
  JsonArray a = d.createNestedArray("chats");
  for (uint8_t i = 0; i < tgFoundCount; i++) {
    JsonObject c = a.createNestedObject();
    c["id"] = tgFound[i].id;     // рядком: точність довгих ID груп
    c["name"] = tgFound[i].name;
  }
  serializeJson(d, out);
}

// Пауза після невдалого з'єднання: без інтернету кожна спроба чекає DNS кілька секунд, а повтор на кожному
// проході циклу могла зупиняти цикл (тест 18.12: сторінки й світлодіод S3 стали). 30 с, далі вдвічі, до 5 хв
#define TG_RETRY_FIRST_MS  30000UL
#define TG_RETRY_MAX_MS    300000UL
static uint32_t tgRetryMs = 0;
static uint32_t tgFailAt = 0;

void telegramProcess() {

  telegramFindProcess();

  if (tgCount == 0) return;
  if (millis() - tgLastSend < TG_SEND_INTERVAL) return;
  if (tgRetryMs && millis() - tgFailAt < tgRetryMs) return;
  if (WiFi.status() != WL_CONNECTED) return;

  // 🔴 КЛЮЧОВЕ
  if (isAudioRunning()) return;

  // додатковий захист по heap
  if (!heapOkForSsl()) {
    static uint32_t lastWarn = 0;
    if (lastWarn == 0 || millis() - lastWarn >= 60000) {
      lastWarn = millis();
      debugLog(LOG_CORE, "Telegram чекає пам'ять: черга=%u largest=%u",
               tgCount, heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    return;
  }

  TgMessage& msg = tgQueue[tgHead];

  String url =
    "/bot" + securityCfg.telegramToken +
    "/sendMessage?chat_id=" + securityCfg.telegramChatId +
    "&text=" + urlEncode(msg.text);

  if (!tgClient.connect("api.telegram.org", 443)) {
    tgFailAt = millis();
    tgRetryMs = tgRetryMs ? min(tgRetryMs * 2, TG_RETRY_MAX_MS) : TG_RETRY_FIRST_MS;
    debugLog(LOG_TG, "Connect failed — повтор через %u с (у черзі %u)", (unsigned)(tgRetryMs / 1000), tgCount);
    return;  // НЕ знімаємо з черги
  }
  tgRetryMs = 0;

  tgClient.print(
    "GET " + url + " HTTP/1.1\r\n"
    "Host: api.telegram.org\r\n"
    "Connection: close\r\n\r\n"
  );

  tgClient.stop();

  // ---- повідомлення відправлено ----
  msg.text = String();   // звільнити heap, не тримати текст до перезапису слота
  tgHead = (tgHead + 1) % TG_QUEUE_SIZE;
  tgCount--;
  tgLastSend = millis();
  persistTgQueue();

  debugLog(LOG_TG, "Done");
}

String urlEncode(const String& s) {
  String out;
  char c;
  char buf[4];

  for (uint16_t i = 0; i < s.length(); i++) {
    c = s[i];

    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      sprintf(buf, "%%%02X", (uint8_t)c);
      out += buf;
    }
  }
  return out;
}
