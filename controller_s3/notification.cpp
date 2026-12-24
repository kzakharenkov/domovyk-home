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
#include "notify.h"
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
// RTC: черга TG між рестартами (стан тривог — у notify.cpp)
// ============================================================

constexpr uint32_t TG_RTC_MAGIC     = 0x54475131;  // "TGQ1"

struct RtcTgQueue
{
    uint32_t magic;
    uint8_t  count;
    uint8_t  pad[3];
    char     text[TG_QUEUE_SIZE][TG_RTC_TEXT_LEN];
    uint32_t crc;
};

static RTC_NOINIT_ATTR RtcTgQueue      rtcTg;

static void persistTgQueue()
{
    for (uint8_t i = 0; i < tgCount; i++)
    {
        const String& t = tgQueue[(tgHead + i) % TG_QUEUE_SIZE].text;
        if (t.length() < TG_RTC_TEXT_LEN) {
            strlcpy(rtcTg.text[i], t.c_str(), TG_RTC_TEXT_LEN);
            continue;
        }
        // довше за копію (список від Клавдії): у RAM — повністю, після рестарту — початок із «…»,
        // обрізаний по межі літери UTF-8
        size_t n = TG_RTC_TEXT_LEN - 4;
        while (n && ((uint8_t)t[n] & 0xC0) == 0x80) n--;
        memcpy(rtcTg.text[i], t.c_str(), n);
        memcpy(rtcTg.text[i] + n, "\xE2\x80\xA6", 4);   // «…» і кінець рядка
    }

    rtcTg.magic = TG_RTC_MAGIC;
    rtcTg.count = tgCount;
    rtcTg.crc = rtcCrc32(&rtcTg, offsetof(RtcTgQueue, crc));
}

static void restoreTgQueue()
{
    if (esp_reset_reason() == ESP_RST_POWERON ||
        rtcTg.magic != TG_RTC_MAGIC ||
        rtcTg.count > TG_QUEUE_SIZE ||
        rtcTg.crc != rtcCrc32(&rtcTg, offsetof(RtcTgQueue, crc)))
    {
        persistTgQueue();
        return;
    }

    for (uint8_t i = 0; i < rtcTg.count; i++)
    {
        rtcTg.text[i][TG_RTC_TEXT_LEN - 1] = 0;
        tgQueue[tgTail].text = rtcTg.text[i];
        tgTail = (tgTail + 1) % TG_QUEUE_SIZE;
        tgCount++;
    }
    if (rtcTg.count)
        debugLog(LOG_CORE, "Після рестарту відновлено повідомлень TG: %u", rtcTg.count);
    persistTgQueue();
}

void initNotifications() {
  tgClient.setClient(&basic_client);
  tgClient.setInsecure();
  tgClient.setBufferSizes(3072 /* rx */, 1024 /* tx */);

  restoreTgQueue();

  // тихий рестарт через фрагментацію heap — без повідомлення
  if (heapGuardSilentBoot())
    return;

  // Два системні повідомлення — обома мовами в прошивці (кілька сотень байтів); решта текстів —
  // у словниках сторінок (WebPages/i18n/, у флеші — /web/i18n/). З 2.2.0 — сповіщення «Старт контролера»
  // (канали вибирає користувач на сторінці сповіщень)
  const bool en = !strcmp(uiLang, "en");
  String msg = String(en ? "♻ Controller restarted " : "♻Веб сервер перезапущено ") + FW_VERSION + " " + FW_BUILD_DATE +
               " · http://" + mdnsHostname + ".local";   // адреса: при кількох контролерах — domovyk-2…

  if (heapGuardRepeatCount() > 1)
    msg += en
      ? String("\n⚠ Reason: memory fragmentation, restart #") + heapGuardRepeatCount() + " in 6 h, looks like a leak"
      : String("\n⚠ Причина: фрагментація пам'яті, ") + heapGuardRepeatCount() + "-й рестарт за 6 год — схоже на витік";

  notifySystem("sys:start", true, en ? "Controller" : "Контролер", msg);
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

// Один буфер «ззовні»: кладе лише задача веб-сервера, забирає лише головний цикл
static char* volatile tgExtPending = nullptr;

bool tgSubmitExternal(char* text)
{
  if (tgExtPending) return false;
  tgExtPending = text;
  return true;
}

bool tgQueueFull()
{
  return tgCount >= TG_QUEUE_SIZE;
}

bool telegramConfigured()
{
  return securityCfg.telegramToken.length() && securityCfg.telegramChatId.length();
}

static void tgTakeExternal()
{
  char* p = tgExtPending;
  if (!p) return;
  tgExtPending = nullptr;
  tgEnqueue(String(p));
  free(p);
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
  tgTakeExternal();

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

  // POST з JSON: кирилиця йде як є (у GET-адресі кожна літера — 6 символів %XX), тож довгий текст (список
  // від Клавдії, до TG_EXT_TEXT_MAX) не роздуває запит. Заголовок і тіло — одним буфером, один запис у TLS
  StaticJsonDocument<128> body;
  body["chat_id"] = securityCfg.telegramChatId.c_str();
  body["text"] = msg.text.c_str();
  size_t bodyLen = measureJson(body);
  char head[96];
  int headLen = snprintf(head, sizeof(head),
                         "Host: api.telegram.org\r\nContent-Type: application/json\r\nContent-Length: %u\r\n",
                         (unsigned)bodyLen);
  String path = "POST /bot" + securityCfg.telegramToken + "/sendMessage HTTP/1.1\r\n";
  size_t reqLen = path.length() + headLen + 21 + bodyLen;   // 21 — "Connection: close\r\n\r\n"
  char* req = (char*)malloc(reqLen + 1);
  if (!req) {
    tgFailAt = millis();
    tgRetryMs = TG_RETRY_FIRST_MS;
    debugLog(LOG_TG, "Немає пам'яті на запит (%u Б) — повтор", (unsigned)reqLen);
    return;
  }
  size_t pos = 0;
  memcpy(req, path.c_str(), path.length()); pos += path.length();
  path = String();   // токен не тримаємо довше, ніж треба
  memcpy(req + pos, head, headLen); pos += headLen;
  memcpy(req + pos, "Connection: close\r\n\r\n", 21); pos += 21;
  serializeJson(body, req + pos, bodyLen + 1); pos += bodyLen;

  if (!tgClient.connect("api.telegram.org", 443)) {
    free(req);
    tgFailAt = millis();
    tgRetryMs = tgRetryMs ? min(tgRetryMs * 2, TG_RETRY_MAX_MS) : TG_RETRY_FIRST_MS;
    debugLog(LOG_TG, "Connect failed — повтор через %u с (у черзі %u)", (unsigned)(tgRetryMs / 1000), tgCount);
    return;  // НЕ знімаємо з черги
  }
  tgRetryMs = 0;

  tgClient.write((const uint8_t*)req, pos);
  free(req);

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
