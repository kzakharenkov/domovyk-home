// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFiClientSecure.h>
#include <SD.h>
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
#include "data.h"   // uiLang
#include "debug_log.h"
#include "securityApi.h"
#include "cloudsync.h"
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

constexpr uint32_t NOTIFY_RTC_MAGIC = 0x4E544631;  // "NTF1"
constexpr uint32_t TG_RTC_MAGIC     = 0x54475131;  // "TGQ1"

struct RtcNotifyEvents
{
    uint32_t magic;
    uint8_t  count;
    uint8_t  pad[3];
    uint32_t id[NOTIFY_RTC_EVENTS];
    uint8_t  flags[NOTIFY_RTC_EVENTS];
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
        rtcEvents.flags[n] = e.flags & (NF_ALERT | NF_TEXT_SENT | NF_AUDIO_SENT);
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
  // у словниках сторінок на SD (WebPages/i18n/)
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

// Текст сповіщення в Telegram: порожній — не надсилати (лише звук або нічого), {name} — назва застосунку
static void notifyText(const char* text, const char* name)
{
    if (!text || !text[0]) return;

    String t(text);
    t.replace("{name}", name);
    tgEnqueue(t);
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
    // Те, що не вдалося обробити (нічний фільтр, тривоги немає в конфігу), —
    // повтор не частіше NOTIFY_RETRY_MS.

    uint32_t now = millis();
    bool any = false;

    for (auto& e : notificationEvents)
    {
        bool active = e.flags & NF_ALERT;
        bool needed = active
            ? !(e.flags & NF_TEXT_SENT) || !(e.flags & NF_AUDIO_SENT)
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

    StaticJsonDocument<64> filter;
    filter["alert"] = true;
    filter["name"] = true;   // {name} у текстах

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

    // ============================================
    // NIGHT FILTER
    // ============================================

    bool night =
        a["night"] | true;

    if (isNightHours() && !night)
        return;   // лишається NF_PENDING — повтор пізніше

    e->flags &= ~NF_PENDING;

    // ============================================
    // ALERT ACTIVE
    // ============================================

    if (e->flags & NF_ALERT)
    {
        if (!(e->flags & NF_TEXT_SENT))
        {
            notifyText(a["alertText"] | "Alert", doc["name"] | "");

            e->flags |= NF_TEXT_SENT;
        }

        if (!(e->flags & NF_AUDIO_SENT))
        {
            audioEnqueue(a["alertAudio"] | "");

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
            notifyText(a["normalText"] | "Normal", doc["name"] | "");
        }

        if (e->flags & NF_AUDIO_SENT)
        {
            audioEnqueue(a["normalAudio"] | "");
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
         heapOkForHeavyTask();
}


void telegramProcess() {

  if (tgCount == 0) return;
  if (millis() - tgLastSend < TG_SEND_INTERVAL) return;
  if (WiFi.status() != WL_CONNECTED) return;

  // 🔴 КЛЮЧОВЕ
  if (isAudioRunning()) return;

  // додатковий захист по heap
  if (!heapOkForHeavyTask()) {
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
    debugLog(LOG_TG, "Connect failed");
    return;  // НЕ знімаємо з черги
  }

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
