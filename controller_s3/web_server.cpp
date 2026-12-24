// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <algorithm>
#include <unistd.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include "mdns.h"          // mdns_hostname_set — зміна імені після перевірки конфлікту
#include <LittleFS.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "battmon.h"   // battLow у /api/info
#include "web_static.h" // файли сайту — по одному за раз
#include <Update.h>
#include "fwsign.h"      // OTA — лише образ, підписаний ключем релізів
#include <esp_heap_caps.h>
#include "version.h"
#include "measurement.h"

#include "espnow_manager.h"
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"
#include "debug_log.h"
#include "securityApi.h"

// Віддача /logs/* шматками під SdLock (див. setupWebServer)
#define LOGS_OPEN_LOCK_MS  500    // відкрити файл і взяти розмір
#define LOGS_CHUNK_LOCK_MS 50     // на шматок; зайнято — RESPONSE_TRY_AGAIN
#define LOGS_CHUNK         2048   // байт за одне читання файлу
#define LOGS_PAGE_DEFAULT  16384  // сторінка журналу /api/log/page
#define LOGS_PAGE_MAX      32768
#define LOGS_PAGE_BUSY_MS  15000  // запас, якщо onDisconnect не прийде
#define DEBUG_LOG_PATH     SD_DIR_LOGS "/debug.csv"
#define LOG_ARCHIVES_MAX   16     // імен архівів журналу у /api/log/archives

// Архів журналу після ротації: debug_РРММДД_ГГХХСС.csv (debug_log.cpp, rotateDebugLog)
static bool isLogArchiveName(const String& n)
{
  if (n.length() != 23 || !n.startsWith("debug_") || !n.endsWith(".csv") || n[12] != '_') return false;
  for (int i = 6; i < 19; i++) if (i != 12 && !isDigit(n[i])) return false;
  return true;
}
#include "cloudsync.h"

AsyncWebServer server(80);

String otaToken;  // активний токен
bool otaAuthorized = false;
volatile uint32_t otaActivityMs = 0;   // останній дозвіл / шматок прошивки — для тайм-ауту в loop()

String uiToken;
bool uiAuthorized = false;

extern volatile uint32_t otaActivityMs;

// Обірвана заливка (зник зв'язок, браузер закрито) не доходить до обробника завершення —
// otaAuthorized лишався true, і loop() стояв до перезапуску. Через 2 хв тиші — скасовуємо.
static volatile uint32_t restartAt = 0;   // 0 — перезапуск не запитано

void requestRestart(uint32_t delayMs) {
  uint32_t t = millis() + delayMs;
  restartAt = t ? t : 1;
}

void restartTick() {
  if (restartAt && (int32_t)(millis() - restartAt) >= 0) {
    debugLog(LOG_CORE, "Перезапуск на запит");
    delay(50);
    ESP.restart();
  }
}

void otaWatchdog() {
  if (!otaAuthorized) return;
  // otaActivityMs оновлює задача AsyncTCP на іншому ядрі: якщо вона запише новіший час після
  // нашого millis(), беззнакова різниця «перекрутиться» в мільярди — тому порівнюємо зі знаком
  uint32_t last = otaActivityMs;
  if ((int32_t)(millis() - last) < (int32_t)OTA_IDLE_TIMEOUT_MS) return;
  if (Update.isRunning()) Update.abort();
  otaAuthorized = false;
  otaToken = "";
  debugLog(LOG_CORE, "[OTA] Немає даних %d с — оновлення скасовано, контролер працює далі",
           OTA_IDLE_TIMEOUT_MS / 1000);
}

// ===== CORS: сторінка одного контролера читає й керує іншим =====
// Головна сторінка, відкрита з будь-якого пристрою в мережі, сама питає інші контролери зі списку
// (/api/apps/status, керування застосунками, вхід за PIN). Браузер дає їй прочитати відповідь лише з
// Access-Control-Allow-Origin. Дозволяємо не всім («*» — тоді будь-який сайт в інтернеті, відкритий удома,
// прочитав би стан будинку), а лише сторінкам самих контролерів зі /controllers.json: http://<ip> і
// http://<host>.local. Список — у ОЗП; перечитує loop() (corsTick), коли файл змінився.
#define CORS_MAX     16
#define CORS_ORIGIN  48

static char corsOrigins[CORS_MAX][CORS_ORIGIN];
static uint8_t corsCount = 0;
static volatile bool corsDirty = true;
static portMUX_TYPE corsMux = portMUX_INITIALIZER_UNLOCKED;

void corsMarkDirty() { corsDirty = true; }

// Перечитати дозволені адреси з /controllers.json (loop; маленький документ, під SdLock)
static void corsReload()
{
  char tmp[CORS_MAX][CORS_ORIGIN];
  uint8_t n = 0;
  {
    SdLock lock(200);
    if (!lock) return;                       // файли зайняті — спробуємо наступного кроку
    corsDirty = false;
    File f = LittleFS.open("/controllers.json");
    if (f) {
      StaticJsonDocument<2048> doc;
      DeserializationError err = deserializeJson(doc, f);
      f.close();
      if (!err) {
        for (JsonObject c : doc["controllers"].as<JsonArray>()) {
          const char* ip = c["ip"] | "";
          const char* host = c["host"] | "";
          if (*ip && n < CORS_MAX) snprintf(tmp[n++], CORS_ORIGIN, "http://%s", ip);
          if (*host && n < CORS_MAX) snprintf(tmp[n++], CORS_ORIGIN, "http://%s.local", host);
        }
      }
    }
  }
  portENTER_CRITICAL(&corsMux);
  memcpy(corsOrigins, tmp, sizeof(tmp));
  corsCount = n;
  portEXIT_CRITICAL(&corsMux);
}

void corsTick()
{
  if (corsDirty) corsReload();
}

// Додати заголовки CORS, якщо запит прийшов зі сторінки контролера зі списку
void corsAddHeaders(AsyncWebServerRequest* request, AsyncWebServerResponse* response)
{
  if (!request->hasHeader("Origin")) return;          // звичайний запит своєї сторінки
  const String& origin = request->header("Origin");
  bool ok = false;
  portENTER_CRITICAL(&corsMux);
  for (uint8_t i = 0; i < corsCount && !ok; i++)
    ok = origin.equalsIgnoreCase(corsOrigins[i]);
  portEXIT_CRITICAL(&corsMux);
  if (!ok) return;
  response->addHeader("Access-Control-Allow-Origin", origin);
  response->addHeader("Vary", "Origin");
}

void sendCors(AsyncWebServerRequest* request, int code, const String& type, const String& body)
{
  AsyncWebServerResponse* response = request->beginResponse(code, type, body);
  corsAddHeaders(request, response);
  request->send(response);
}

// Попередній запит браузера перед POST з JSON (Content-Type: application/json)
static void corsPreflight(const char* path)
{
  server.on(path, HTTP_OPTIONS, [](AsyncWebServerRequest* request) {
    AsyncWebServerResponse* response = request->beginResponse(204);
    corsAddHeaders(request, response);
    response->addHeader("Access-Control-Allow-Methods", "GET, POST");
    response->addHeader("Access-Control-Allow-Headers", "Content-Type");
    response->addHeader("Access-Control-Max-Age", "600");
    request->send(response);
  });
}

// ===== Ім'я в мережі й пошук інших контролерів =====
// Ім'я вибирається один раз — на першому старті (id 5 ще немає в settings.json): «domovyk», а якщо
// воно зайняте — name-2, name-3…; далі ім'я лише з налаштувань і саме не змінюється.
// Як стек mDNS ESP-IDF вирішує конфлікт (перевірено 2026-11-29): хто з двох лишить ім'я, визначає
// порівняння записів (тут виграла вища IP), а не черговість — новачок зі збереженим «domovyk» відібрав
// ім'я в основного, і стек основного прямо під час роботи перейменував його на domovyk-2. Тому ім'я, яке
// вже хтось тримає, ми стеку не віддаємо взагалі:
//  - на кожному старті зайняті імена — з пошуку служби _domovyk._tcp (контролери з 1.1.88) і з трьох
//    запитів імені (старші прошивки службу не оголошують, запит може загубитись);
//  - перший старт: перше вільне з name, name-2…; через MDNS_CHECK_MS зберігаємо ім'я, яке стек справді
//    тримає;
//  - збережене ім'я зайняте: працюємо під тимчасовим name-N (НЕ зберігаємо), у журналі — попередження;
//    раз на MDNS_RETRY_MS асинхронно питаємо, чи ім'я звільнилось, і беремо його лише після двох
//    поспіль «вільно» з паузою MDNS_FREE_GAP_MS;
//  - знайдені контролери самі додаються в /controllers.json (або в них оновлюється IP).
// Поки питаємо мережу, оголошуємо себе службовим ім'ям — інакше відповіли б самі собі.

#define MDNS_SVC          "_domovyk"
#define MDNS_PROTO        "_tcp"
#define MDNS_CHECK_MS     8000UL     // стек mDNS перевіряє ім'я ~1 с — звіряємо з запасом
#define MDNS_RETRY_MS     600000UL   // чи звільнилось збережене ім'я — раз на 10 хв
#define MDNS_FREE_GAP_MS  30000UL    // друга перевірка «вільно» перед тим, як брати ім'я
#define MDNS_HOST_TIMEOUT 2000       // мс збору відповідей на запит імені
#define MDNS_SCAN_FIRST   30000UL    // перший пошук контролерів після старту
#define MDNS_SCAN_MS      600000UL   // далі — раз на 10 хв
#define MDNS_SCAN_TIMEOUT 3000       // мс збору відповідей
#define MDNS_MAX_PEERS    8

struct MdnsPeer { char host[33]; uint32_t ip; };

static char     mdnsWanted[33];      // збережене (або вибране на першому старті) ім'я
static bool     mdnsStarted = false;
static uint32_t mdnsCheckAt = 0;     // 0 — звіряти не треба
static uint32_t mdnsRetryAt = 0;     // 0 — чекати звільнення імені не треба
static uint8_t  mdnsFreeSeen = 0;    // скільки разів поспіль ім'я було вільне
static uint32_t mdnsScanAt  = 0;
static mdns_search_once_t* mdnsSearch = nullptr;     // пошук контролерів
static mdns_search_once_t* mdnsHostQuery = nullptr;  // чи тримає хтось mdnsWanted
bool mdnsNameConflict = false;       // збережене ім'я тримає інший пристрій

// Відповіді на пошук служби → масив без себе й без повторів
static uint8_t collectPeers(mdns_result_t* res, MdnsPeer* out, uint8_t max)
{
  uint8_t n = 0;
  uint32_t self = (uint32_t)WiFi.localIP();
  for (mdns_result_t* r = res; r && n < max; r = r->next) {
    if (!r->hostname) continue;
    uint32_t ip = 0;
    for (mdns_ip_addr_t* a = r->addr; a; a = a->next)
      if (a->addr.type == ESP_IPADDR_TYPE_V4) { ip = a->addr.u_addr.ip4.addr; break; }
    if (!ip || ip == self) continue;
    bool dup = false;
    for (uint8_t i = 0; i < n; i++) if (out[i].ip == ip) dup = true;
    if (dup) continue;
    strlcpy(out[n].host, r->hostname, sizeof(out[n].host));
    out[n].ip = ip;
    n++;
  }
  return n;
}

// Чи зайняте ім'я (знайдене пошуком служби або відповідає на запит) — лише на старті (блокує до 3 с)
static bool hostTaken(const char* host, const MdnsPeer* peers, uint8_t n)
{
  for (uint8_t i = 0; i < n; i++)
    if (!strcasecmp(peers[i].host, host)) {
      debugLog(LOG_CORE, "[mDNS] %s.local уже має контролер %s", host, IPAddress(peers[i].ip).toString().c_str());
      return true;
    }
  for (int i = 0; i < 3; i++) {
    IPAddress other = MDNS.queryHost(host, 1000);
    if (other != IPAddress() && other != WiFi.localIP()) {
      debugLog(LOG_CORE, "[mDNS] %s.local уже зайняте (%s)", host, other.toString().c_str());
      return true;
    }
  }
  return false;
}

bool startMDNS(const char* name) {
  char probe[24];
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(probe, sizeof(probe), "domovyk-probe-%02x%02x", mac[4], mac[5]);

  if (!MDNS.begin(probe)) {
    debugLog(LOG_CORE, "[mDNS] Failed");
    return false;
  }

  MdnsPeer peers[MDNS_MAX_PEERS];
  uint8_t np = 0;
  mdns_result_t* res = nullptr;
  if (mdns_query_ptr(MDNS_SVC, MDNS_PROTO, MDNS_SCAN_TIMEOUT, 20, &res) == ESP_OK) {
    np = collectPeers(res, peers, MDNS_MAX_PEERS);
    mdns_query_results_free(res);
  }

  strlcpy(mdnsWanted, name, sizeof(mdnsWanted));
  char chosen[33];
  strlcpy(chosen, name, sizeof(chosen));
  for (int n = 2; n <= 9 && hostTaken(chosen, peers, np); n++)
    snprintf(chosen, sizeof(chosen), "%.29s-%d", name, n);

  mdnsNameConflict = mdnsNameSaved && strcasecmp(chosen, mdnsWanted) != 0;
  if (mdnsNameConflict) {
    debugLog(LOG_CORE, "[mDNS] увага: %s.local тримає інший пристрій — поки адреса %s.local (не зберігаю); "
             "ім'я повернеться, щойно звільниться. Якщо в мережі два контролери з одним ім'ям — змініть його "
             "в налаштуваннях одного з них", mdnsWanted, chosen);
    mdnsRetryAt = millis() + MDNS_RETRY_MS;
  }
  if (!mdnsNameSaved) strlcpy(mdnsWanted, chosen, sizeof(mdnsWanted));

  if (mdns_hostname_set(chosen) != ESP_OK) {
    debugLog(LOG_CORE, "[mDNS] не вдалося задати ім'я %s", chosen);
    return false;
  }
  strlcpy(mdnsHostname, chosen, sizeof(mdnsHostname));

  // Служба, за якою контролери знаходять один одного, і звичайна веб-служба
  mdns_txt_item_t txt[] = { { "fw", FW_VERSION } };
  mdns_service_add(NULL, MDNS_SVC, MDNS_PROTO, 80, txt, 1);
  mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);

  mdnsStarted = true;
  mdnsCheckAt = millis() + MDNS_CHECK_MS;
  mdnsScanAt  = millis() + MDNS_SCAN_FIRST;
  debugLog(LOG_CORE, "[mDNS] http://%s.local (знайдено інших контролерів: %u)", chosen, np);
  return true;
}

// Яке ім'я стек mDNS справді тримає після перевірки в мережі
static void mdnsCheckName()
{
  char actual[64] = "";              // mdns_hostname_get вимагає буфер MDNS_NAME_BUF_LEN
  if (mdns_hostname_get(actual) != ESP_OK || !actual[0]) return;

  if (!mdnsNameSaved) {              // перший старт: ім'я, яке стек визнав вільним, — назавжди
    strlcpy(mdnsWanted, actual, sizeof(mdnsWanted));
    strlcpy(mdnsHostname, actual, sizeof(mdnsHostname));
    mdnsNameSaved = saveMdnsName(actual);
    debugLog(LOG_CORE, "[mDNS] ім'я %s вибрано — %s", actual,
             mdnsNameSaved ? "збережено в налаштуваннях" : "НЕ збережено (повтор за хвилину)");
    if (!mdnsNameSaved) mdnsCheckAt = millis() + 60000UL;
    return;
  }

  if (strcasecmp(actual, mdnsHostname)) {   // стек перейменував нас уже після перевірки (гонка)
    debugLog(LOG_CORE, "[mDNS] стек змінив адресу %s.local → %s.local (ім'я в мережі зайняте)", mdnsHostname, actual);
    strlcpy(mdnsHostname, actual, sizeof(mdnsHostname));
  }
  bool conflict = strcasecmp(actual, mdnsWanted) != 0;
  if (!conflict && mdnsNameConflict) debugLog(LOG_CORE, "[mDNS] ім'я %s.local повернуто", actual);
  if (conflict && !mdnsRetryAt && !mdnsHostQuery) mdnsRetryAt = millis() + MDNS_RETRY_MS;
  mdnsNameConflict = conflict;
}

// Збережене ім'я зайняте: асинхронно питаємо, чи воно звільнилось; беремо після двох «вільно» поспіль
static void mdnsReclaimTick(uint32_t now)
{
  if (!mdnsHostQuery) {
    if (!mdnsRetryAt || (int32_t)(now - mdnsRetryAt) < 0) return;
    mdnsRetryAt = 0;
    if (WiFi.status() != WL_CONNECTED) { mdnsRetryAt = now + MDNS_RETRY_MS; return; }
    mdnsHostQuery = mdns_query_async_new(mdnsWanted, NULL, NULL, MDNS_TYPE_A, MDNS_HOST_TIMEOUT, 1, NULL);
    if (!mdnsHostQuery) mdnsRetryAt = now + MDNS_RETRY_MS;
    return;
  }

  mdns_result_t* res = nullptr;
  if (!mdns_query_async_get_results(mdnsHostQuery, 0, &res, NULL)) return;   // ще збираємо
  bool taken = res != nullptr;
  if (res) mdns_query_results_free(res);
  mdns_query_async_delete(mdnsHostQuery);
  mdnsHostQuery = nullptr;

  if (taken) {
    mdnsFreeSeen = 0;
    mdnsRetryAt = now + MDNS_RETRY_MS;
  } else if (++mdnsFreeSeen < 2) {
    mdnsRetryAt = now + MDNS_FREE_GAP_MS;
  } else {
    mdnsFreeSeen = 0;
    debugLog(LOG_CORE, "[mDNS] %s.local звільнилось — повертаю ім'я", mdnsWanted);
    if (mdns_hostname_set(mdnsWanted) == ESP_OK) {
      strlcpy(mdnsHostname, mdnsWanted, sizeof(mdnsHostname));
      mdnsCheckAt = now + MDNS_CHECK_MS;
    } else {
      mdnsRetryAt = now + MDNS_RETRY_MS;
    }
  }
}

// Контролер у /controllers.json: за ім'ям в мережі оновлює IP, за IP дописує ім'я, інакше додає
static bool upsertController(JsonArray arr, const char* host, uint32_t ip)
{
  String ipStr = IPAddress(ip).toString();
  JsonObject byIp;
  for (JsonObject c : arr) {
    const char* h = c["host"] | "";
    const char* cip = c["ip"] | "";
    if (*h && !strcasecmp(h, host)) {
      if (ipStr == cip) return false;
      c["ip"] = ipStr;                // DHCP видав іншу адресу
      return true;
    }
    if (byIp.isNull() && ipStr == cip) byIp = c;
  }
  if (!byIp.isNull()) {
    byIp["host"] = host;
    return true;
  }
  JsonObject c = arr.createNestedObject();
  c["name"] = host;                   // назву користувач змінить у налаштуваннях
  c["host"] = host;
  c["ip"]   = ipStr;
  return true;
}

// Знайдені контролери (і сам цей) — у /controllers.json, щоб не вписувати їх вручну
static void syncControllersFile(const MdnsPeer* peers, uint8_t n)
{
  StaticJsonDocument<2048> doc;
  SdLock lock(200);
  if (!lock) return;                  // файли зайняті — наступного разу

  if (LittleFS.exists("/controllers.json")) {
    File f = LittleFS.open("/controllers.json");
    if (!f) return;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) {                        // зіпсований чи завеликий файл не переписуємо
      debugLog(LOG_CORE, "[mDNS] controllers.json не прочитано (%s) — список не оновлено", err.c_str());
      return;
    }
  }
  if (!doc.is<JsonObject>()) doc.to<JsonObject>();
  JsonArray arr = doc["controllers"];
  if (arr.isNull()) arr = doc.createNestedArray("controllers");

  bool changed = upsertController(arr, mdnsHostname, (uint32_t)WiFi.localIP());
  for (uint8_t i = 0; i < n; i++)
    changed |= upsertController(arr, peers[i].host, peers[i].ip);
  if (!changed) return;
  if (doc.overflowed()) {
    debugLog(LOG_CORE, "[mDNS] controllers.json: забагато контролерів — список не оновлено");
    return;
  }

  File f = LittleFS.open("/controllers_d.tmp", FILE_WRITE);
  if (!f) return;
  serializeJson(doc, f);
  f.close();
  if (sdReplaceFile("/controllers_d.tmp", "/controllers.json")) {
    corsMarkDirty();
    debugLog(LOG_CORE, "[mDNS] список контролерів оновлено (знайдено інших: %u)", n);
  }
}

// Крок циклу: звірка імені, повернення свого імені, пошук контролерів — без блокувань
void mdnsTick()
{
  corsTick();                         // список дозволених сторінок для CORS
  if (!mdnsStarted) return;
  uint32_t now = millis();

  if (mdnsCheckAt && (int32_t)(now - mdnsCheckAt) >= 0) {
    mdnsCheckAt = 0;
    mdnsCheckName();
  }

  mdnsReclaimTick(now);

  if (!mdnsSearch && (int32_t)(now - mdnsScanAt) >= 0) {
    mdnsScanAt = now + MDNS_SCAN_MS;
    if (WiFi.status() == WL_CONNECTED)
      mdnsSearch = mdns_query_async_new(NULL, MDNS_SVC, MDNS_PROTO, MDNS_TYPE_PTR, MDNS_SCAN_TIMEOUT, 20, NULL);
  }

  if (mdnsSearch) {
    mdns_result_t* res = nullptr;
    if (!mdns_query_async_get_results(mdnsSearch, 0, &res, NULL)) return;   // ще збираємо
    MdnsPeer peers[MDNS_MAX_PEERS];
    uint8_t n = collectPeers(res, peers, MDNS_MAX_PEERS);
    if (res) mdns_query_results_free(res);
    mdns_query_async_delete(mdnsSearch);
    mdnsSearch = nullptr;
    syncControllersFile(peers, n);
  }
}


void setupDebudLogApi()
{
server.on("/api/log/tag", HTTP_GET,
[](AsyncWebServerRequest *request)
{
    if (!request->hasParam("tag"))
    {
        request->send(400, "text/plain", "Missing tag");
        return;
    }

    String tagName =
        request->getParam("tag")->value();

    bool enabled = false;

    if (request->hasParam("enabled"))
    {
        enabled =
            request->getParam("enabled")->value() == "1";
    }

    LogTag tag;

    if (!stringToLogTag(tagName.c_str(), tag))
    {
        request->send(404,
                     "text/plain",
                     "Unknown tag");
        return;
    }

    if (enabled)
        enableLogTag(tag);
    else
        disableLogTag(tag);

    saveDebugSettings();

    request->send(200,
                 "text/plain",
                 "OK");
});

server.on("/api/log/enableAll", HTTP_GET,
[](AsyncWebServerRequest *request)
{
    uint32_t mask = 0;

    for (size_t i = 0; i < TAG_COUNT; i++)
    {
        mask |= tagMap[i].tag;
    }

    loggerCfg.enabledTags = mask;

    saveDebugSettings();

    request->send(
        200,
        "text/plain",
        "OK");
});
server.on("/api/log/disableAll", HTTP_GET,
[](AsyncWebServerRequest *request)
{
    loggerCfg.enabledTags = 0;

    saveDebugSettings();

    request->send(
        200,
        "text/plain",
        "OK");
});
server.on("/api/log/output", HTTP_GET,
[](AsyncWebServerRequest *request)
{
    if (!request->hasParam("target") ||
        !request->hasParam("enabled"))
    {
        request->send(400, "text/plain", "Missing params");
        return;
    }

    String target =
        request->getParam("target")->value();

    bool enabled =
        request->getParam("enabled")->value().toInt();

    if (target == "serial")
    {
        loggerCfg.serialEnabled = enabled;
    }
    else if (target == "sd")
    {
        loggerCfg.sdEnabled = enabled;
    }
    else
    {
        request->send(
            400,
            "text/plain",
            "Invalid target");

        return;
    }

    saveDebugSettings();

    request->send(
        200,
        "text/plain",
        "OK");
});

server.on("/api/log/status",
          HTTP_GET,
          [](AsyncWebServerRequest *request)
{
    StaticJsonDocument<2048> doc;

    doc["serial"] =
        loggerCfg.serialEnabled;

    doc["sd"] =
        loggerCfg.sdEnabled;

    doc["enabledTags"] =
        loggerCfg.enabledTags;

    JsonArray tags =
        doc.createNestedArray("tags");

    for (size_t i = 0; i < TAG_COUNT; i++)
    {
        JsonObject t =
            tags.createNestedObject();

        t["name"] =
            tagMap[i].name;

        t["enabled"] =
            (loggerCfg.enabledTags &
             static_cast<uint32_t>(tagMap[i].tag)) != 0;
    }

    String out;
    serializeJson(doc, out);

    request->send(
        200,
        "application/json",
        out);
});
}
void setupWebServer() {

  // перший обробник: при вичерпаному heap одразу 503 (web_static.cpp)
  server.addHandler(newLowMemGuardHandler());

  /* ===== API ===== */

  server.on("/api/info", HTTP_GET, [](AsyncWebServerRequest *req) {
    apiInfoAsync(req);
  });

  setupOTAAsync();
  setupRestApi();   // /api/data та /api/rest/* (extdata.cpp)
  setupBoardioApi();   // /api/gpio — виводи J5/J6 (boardio.cpp)
  setupftp();
  setupUIauth();
  setupControlApi();

  setupProvisionListApi();
  setupDeviceTypesApi();
  applicationSetup();
  saveApplication();
  SetupProvisionAddAPI();
  SetupDeviceAPI();
  SetupProvisionDeleteAPI();
  SetupDeviceDeleteAPI();
  SetupDeviceSaveAPI();
  setupApplicationApi();
  setupScheduarAPI();
  setupDebudLogApi();
  securityApiSetup();
  setupNodeOtaApi();
  setupExploreApi();
  setupVoiceOtaApi();     // OTA Клавдії: образ у флеші, нода забирає сама
  setupMemoryApi();
  setupRemoteControllersAPI();
  setupIconsAPI();        // набір іконок «Мої» сторінки застосунків
  setupNotifyApi();       // сповіщення й канали (/notifications.json, /channels.json)
  // CORS: POST з JSON від сторінки іншого контролера — спершу OPTIONS
  corsPreflight("/api/auth/ui");
  corsPreflight("/api/settings/set");
  corsPreflight("/api/controls/set");
  corsPreflight("/api/scheduler/save");   // розклад редагують і сторінки інших контролерів
  
server.on( "/api/settings", HTTP_GET, handleGetSettings);
server.on("/api/settings", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL, handleSaveSettings);  
  /* ===== ROOT ===== */
  // Корінь — завжди переадресація, і під час обміну з хмарою (wifiClientBusy) теж: статика й так
  // віддається з задачі AsyncTCP, а порожня 429 тут давала білу сторінку з першого разу (05.12)
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->redirect("/index.html");
  });

  server.on("/api/restart", HTTP_POST, [](AsyncWebServerRequest *req) {
  if (!checkUiAuth(req)) return;   // перезапуск — лише після входу за PIN
  req->send(200, "application/json", "{\"status\":\"restarting\"}");
  requestRestart();    // виконає loop() — відповідь устигне піти в сокет
  });
        
  // логи — без кешу (logs.html читає debug.csv наживо). Не serveStatic: той читає
  // файл із задачі AsyncTCP без SdLock, а loop() у цей час дописує debug.csv —
  // FatFs одночасну роботу з одним файлом не захищає (BUG-12, BUG-33).
  // Шматками під коротким замком, як образ вузла в node_ota.cpp
  server.on("/logs/*", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!staticGuard(request)) { request->send(404, "text/plain", "404"); return; }
    if (!checkUiAuth(request)) return;   // у журналі — події дому й назви пристроїв

    String name = request->url().substring(strlen("/logs/"));
    if (name.length() == 0 || name.indexOf('/') >= 0) {
      request->send(404, "text/plain", "404");
      return;
    }

    String path = String(SD_DIR_LOGS "/") + name;
    size_t size = 0;

    {
      SdLock sdGuard(LOGS_OPEN_LOCK_MS);
      if (!sdGuard) { request->send(503, "text/plain", "SD_BUSY"); return; }

      File f = LittleFS.open(path, FILE_READ);
      if (!f) { request->send(404, "text/plain", "404"); return; }
      size = f.size();   // що допишеться під час віддачі — вже в наступний запит
      f.close();
    }

    AsyncWebServerResponse* r = request->beginResponse(
      path.endsWith(".csv") ? "text/csv; charset=utf-8" : "text/plain; charset=utf-8",
      size,
      [path, size](uint8_t* buf, size_t maxLen, size_t index) -> size_t
      {
        if (index >= size) return 0;

        SdLock sdGuard(LOGS_CHUNK_LOCK_MS);
        if (!sdGuard) return RESPONSE_TRY_AGAIN;

        File f = LittleFS.open(path, FILE_READ);
        if (!f) return 0;

        size_t want = size - index;
        if (want > maxLen) want = maxLen;
        if (want > LOGS_CHUNK) want = LOGS_CHUNK;

        size_t n = f.seek(index) ? f.read(buf, want) : 0;
        f.close();
        return n;
      });
    r->addHeader("Cache-Control", "no-cache");
    request->send(r);
  });

  // Журнал сторінками: logs.html більше не тягне весь debug.csv (до 1 МБ) — така відповідь
  // з ~500 шматків під SdLock вичерпувала heap і вішала веб-сервер (2026-11-23).
  //   GET /api/log/page?before=N[&size=S] — S байт перед зміщенням N (без N — хвіст файлу)
  //   GET /api/log/page?from=N[&size=S]   — від зміщення N до кінця, не більше S (дозавантаження)
  //   &file=debug_РРММДД_ГГХХСС.csv — те саме з архіву після ротації (з 2.1.11; інші імена — 400)
  // Межі сторінки — заголовки X-Log-Start / X-Log-End / X-Log-Size; рядки, розрізані межею,
  // дорізає сторінка. Одночасно — лише один запит (інакше 503 BUSY).
  server.on("/api/log/page", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!checkUiAuth(request)) return;
    static volatile uint32_t busySince = 0;            // 0 — вільно

    String path = DEBUG_LOG_PATH;
    if (request->hasParam("file")) {
      String n = request->getParam("file")->value();
      if (!isLogArchiveName(n)) { request->send(400, "text/plain", "BAD_FILE"); return; }
      path = String(SD_DIR_LOGS "/") + n;
    }

    uint32_t now = millis();
    if (busySince && now - busySince < LOGS_PAGE_BUSY_MS) {
      request->send(503, "text/plain", "BUSY");
      return;
    }

    size_t pageSize = LOGS_PAGE_DEFAULT;
    if (request->hasParam("size")) {
      long s = request->getParam("size")->value().toInt();
      if (s > 0) pageSize = (size_t)min((long)LOGS_PAGE_MAX, s);
    }

    size_t fileSize = 0;
    {
      SdLock sdGuard(LOGS_OPEN_LOCK_MS);
      if (!sdGuard) { request->send(503, "text/plain", "SD_BUSY"); return; }

      File f = LittleFS.open(path, FILE_READ);
      if (!f) { request->send(404, "text/plain", "NO_FILE"); return; }
      fileSize = f.size();
      f.close();
    }

    size_t start, end;
    if (request->hasParam("from")) {
      long from = request->getParam("from")->value().toInt();
      start = (from > 0) ? min((size_t)from, fileSize) : 0;
      end   = min(fileSize, start + pageSize);
    } else {
      long before = request->hasParam("before")
                    ? request->getParam("before")->value().toInt() : -1;
      end   = (before >= 0) ? min((size_t)before, fileSize) : fileSize;
      start = (end > pageSize) ? end - pageSize : 0;
    }
    size_t len = end - start;

    busySince = now ? now : 1;
    request->onDisconnect([]() { busySince = 0; });

    AsyncWebServerResponse* r = request->beginResponse(
      "text/plain; charset=utf-8",
      len,
      [start, len, path](uint8_t* buf, size_t maxLen, size_t index) -> size_t
      {
        if (index >= len) { busySince = 0; return 0; }

        SdLock sdGuard(LOGS_CHUNK_LOCK_MS);
        if (!sdGuard) return RESPONSE_TRY_AGAIN;

        File f = LittleFS.open(path, FILE_READ);
        if (!f) return 0;

        size_t want = len - index;
        if (want > maxLen) want = maxLen;
        if (want > LOGS_CHUNK) want = LOGS_CHUNK;

        size_t n = f.seek(start + index) ? f.read(buf, want) : 0;
        f.close();
        if (index + n >= len) busySince = 0;
        return n;
      });
    r->addHeader("Cache-Control", "no-cache");
    r->addHeader("X-Log-Start", String(start));
    r->addHeader("X-Log-End", String(end));
    r->addHeader("X-Log-Size", String(fileSize));
    r->addHeader("Access-Control-Expose-Headers", "X-Log-Start, X-Log-End, X-Log-Size");
    request->send(r);
  });

  // Архіви журналу, новіші першими: ["debug_261222_125022.csv", …] — logs.html дочитує їх
  // тими самими сторінками, коли фільтр сягає раніше за початок debug.csv (з 2.1.11)
  server.on("/api/log/archives", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!checkUiAuth(request)) return;
    String names[LOG_ARCHIVES_MAX];
    int n = 0;
    {
      SdLock sdGuard(LOGS_OPEN_LOCK_MS);
      if (!sdGuard) { request->send(503, "text/plain", "SD_BUSY"); return; }
      File dir = LittleFS.open(SD_DIR_LOGS);
      if (dir && dir.isDirectory()) {
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
          String nm = f.name();
          f.close();
          int sl = nm.lastIndexOf('/');
          if (sl >= 0) nm = nm.substring(sl + 1);
          if (!isLogArchiveName(nm)) continue;
          if (n < LOG_ARCHIVES_MAX) names[n++] = nm;
          else {                                         // тримаємо найновіші
            int mi = 0;
            for (int i = 1; i < n; i++) if (names[i] < names[mi]) mi = i;
            if (names[mi] < nm) names[mi] = nm;
          }
        }
      }
      if (dir) dir.close();
    }
    std::sort(names, names + n, [](const String& a, const String& b) { return a > b; });
    AsyncResponseStream* r = request->beginResponseStream("application/json");
    r->print('[');
    for (int i = 0; i < n; i++) { if (i) r->print(','); r->print('"'); r->print(names[i]); r->print('"'); }
    r->print(']');
    r->addHeader("Cache-Control", "no-cache");
    request->send(r);
  });

  // Наповнення файлів з релізу (O8): поки немає веб-інтерфейсу — вбудована сторінка з прогресом.
  // Без PIN лише доки інтерфейсу немає (чистий контролер); потім — як решта API
  auto fillPage = [](AsyncWebServerRequest *request) {
    // Файлів немає або оновлення файлів після нової версії — сторінка прогресу (далі сама відкриє інтерфейс)
    if (sdFillWebMissing() || sdFillSetupMode()) request->send_P(200, "text/html; charset=utf-8", SDFILL_PAGE);
    else if (!sendSdFile(request, SD_DIR_WEB "/index.html", "text/html", true)) request->send(404, "text/plain", "404");
  };
  server.on("/", HTTP_GET, fillPage);
  // index.html — лише в режимі наповнення; інакше її віддає черга статики (там і ETag / 304)
  server.on("/index.html", HTTP_GET, fillPage)
    .setFilter([](AsyncWebServerRequest*) { return sdFillWebMissing() || sdFillSetupMode(); });
  server.on("/api/sdfill/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    AsyncResponseStream *r = request->beginResponseStream("application/json");
    sdFillStatusJson(*r);
    request->send(r);
  });
  server.on("/api/sdfill/start", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!sdFillWebMissing() && !checkUiAuth(request)) { request->send(403); return; }
    sdFillStart(request->hasParam("full") || sdFillWebMissing());
    request->send(200, "application/json", "{\"ok\":true}");
  });

  // корінь сайту — тека /web; конфіги з кореня статикою не віддаються.
  // Не serveStatic: той відкривав файли паралельно й виснажував heap — див. web_static.cpp
  server.addHandler(newWebStaticHandler());


  /* ===== 404 ===== */
  server.onNotFound([](AsyncWebServerRequest *req) {
    req->send(404, "text/plain", "404");
  });

  server.begin();
  debugLog(LOG_CORE, "[WEB] Async server started");
}



void setupUIauth()
{
  // Перший вхід: чи задано PIN. Без PIN інтерфейс показує лише сторінку створення PIN
server.on("/api/auth/state", HTTP_GET, [](AsyncWebServerRequest *request) {
  request->send(200, "application/json",
                securityCfg.otaPin.isEmpty() ? "{\"pinSet\":false}" : "{\"pinSet\":true}");
});

// Задати PIN — лише поки його немає (далі PIN змінюється в налаштуваннях безпеки за PIN)
server.on(
  "/api/auth/setpin",
  HTTP_POST,
  [](AsyncWebServerRequest *request) {},
  NULL,
  [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    static String body;
    if (index == 0) { body = ""; body.reserve(total); }
    body.concat((const char*)data, len);
    if (index + len != total) return;

    if (!securityCfg.otaPin.isEmpty()) {
      request->send(409, "text/plain", "PIN_ALREADY_SET");
      return;
    }

    StaticJsonDocument<128> doc;
    if (deserializeJson(doc, body)) {
      request->send(400, "text/plain", "BAD JSON");
      return;
    }

    String pin = doc["pin"] | "";
    bool digits = pin.length() >= 4 && pin.length() <= 10;
    for (size_t i = 0; digits && i < pin.length(); i++) digits = isdigit((unsigned char)pin[i]);
    if (!digits) {
      request->send(400, "text/plain", "PIN_4_10_DIGITS");
      return;
    }

    securityCfg.otaPin = pin;
    saveSecuritySettings();

    uiToken = String(random(100000, 999999));
    uiAuthorized = true;
    debugLog(LOG_CORE, "PIN задано, перший вхід");
    request->send(200, "text/plain", uiToken);
  }
);

// Майстер першого входу: де стоїть контролер — часовий пояс (POSIX TZ) і координати (погода, сонце).
// Координати округлюються до 0,01° (~1 км): точна адреса не потрібна й ніде не зберігається
server.on(
  "/api/setup/location",
  HTTP_POST,
  [](AsyncWebServerRequest *request) {},
  NULL,
  [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    static String body;
    if (index == 0) { body = ""; body.reserve(total); }
    body.concat((const char*)data, len);
    if (index + len != total) return;
    if (!checkUiAuth(request)) return;

    StaticJsonDocument<256> doc;
    if (deserializeJson(doc, body)) {
      request->send(400, "text/plain", "BAD JSON");
      return;
    }
    const char* tz = doc["tz"] | "";
    float la = doc["lat"] | 999.0f;
    float lo = doc["lon"] | 999.0f;
    if (!tzValid(tz) || la < -90 || la > 90 || lo < -180 || lo > 180) {
      request->send(400, "text/plain", "BAD_VALUES");
      return;
    }
    la = roundf(la * 100) / 100;
    lo = roundf(lo * 100) / 100;
    if (!saveLocationSettings(tz, la, lo)) {
      request->send(500, "text/plain", "SAVE_FAILED");
      return;
    }
    loadSettings();
    debugLog(LOG_CORE, "[SETUP] часовий пояс і координати задано");
    request->send(200, "application/json", "{\"ok\":true}");
  }
);

server.on(
  "/api/auth/ui",
  HTTP_POST,
  [](AsyncWebServerRequest *request) {},
  NULL,
  [](AsyncWebServerRequest *request,
     uint8_t *data,
     size_t len,
     size_t index,
     size_t total) {

    static String body;

    if (index == 0) {
      body = "";
      body.reserve(total);
    }

    body.concat((const char*)data, len);   // data не закінчується нулем
    if (index + len != total) return;

    StaticJsonDocument<128> doc;
    if (deserializeJson(doc, body)) {
      sendCors(request, 400, "text/plain", "BAD JSON");
      return;
    }

    // PIN ще не задано — вхід не відкриваємо: спершу /api/auth/setpin
    if (securityCfg.otaPin.isEmpty()) {
      sendCors(request, 409, "text/plain", "NO_PIN");
      return;
    }

    if (doc["pin"].as<String>() != securityCfg.otaPin) {   // uiPin з security_settings.json
      sendCors(request, 401, "text/plain", "FAIL");
      return;
    }

    uiToken = String(random(100000, 999999));
    uiAuthorized = true;

    debugLog(LOG_CORE, "Вхід в інтерфейс за PIN");   // сам токен у журнал не пишемо: журнал читається без PIN
    
    sendCors(request, 200, "text/plain", uiToken);
  }
);

server.on("/ftp.html", HTTP_GET, [](AsyncWebServerRequest *request) {
  if (!checkUiAuth(request)) return;

  if (!sendSdFile(request, SD_DIR_WEB "/ftp.html", "text/html", true)) request->send(404, "text/plain", "404");
});

}




void setupOTAAsync() {

  server.on(
    "/api/auth/ota",
    HTTP_POST,
    [](AsyncWebServerRequest *request) {
      // нічого
    },
    NULL,
    [](AsyncWebServerRequest *request,
       uint8_t *data,
       size_t len,
       size_t index,
       size_t total) {

      static String body;

      if (index == 0) {
        body = "";
        body.reserve(total);
      }

      body.concat((const char*)data, len);   // data не закінчується нулем

      if (index + len != total) return;

      StaticJsonDocument<128> doc;
      DeserializationError err = deserializeJson(doc, body);

      if (err) {
        request->send(400, "text/plain", "BAD JSON");
        return;
      }

      if (securityCfg.otaPin.isEmpty()) {          // без PIN оновлення не дозволяємо
        request->send(409, "text/plain", "NO_PIN");
        return;
      }

      if (doc["pin"].as<String>() != securityCfg.otaPin) {
        request->send(401, "text/plain", "FAIL");
        return;
      }

      // Заливка тримає буфери AsyncTCP і Update: з фрагментованою пам'яттю вона обривалась
      // посередині й контролер «висів» (24.11). Краще одразу відмовити з поясненням.
      // Обмін із хмарою (HTTPS, ~16 КБ буферів TLS) зараз іде — пам'ять, яку бачимо нижче, от-от зменшиться.
      // Дозвіл не даємо, клієнт повторює за кілька секунд (update.html, ota.sh)
      if (wifiClientBusy) {
        request->send(503, "text/plain", "BUSY: обмін із хмарою, повторіть за кілька секунд");
        return;
      }

      if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < OTA_MIN_BLOCK) {
        request->send(503, "text/plain", "LOW_MEMORY: перезапустіть контролер і повторіть оновлення");
        return;
      }

      otaToken = String(random(100000, 999999));
      otaAuthorized = true;
      otaActivityMs = millis();

      
      debugLog(LOG_CORE, "[OTA] Дозвіл на оновлення за PIN");
      request->send(200, "text/plain", otaToken);
    }
  );
  // Причина відмови (образ іншого чипа, без підпису) — відповідь «FAIL: …», а не OK, і без перезапуску:
  // у розділ OTA нічого не записано або запис скасовано
  static const char* otaReject;
  server.on(
    "/update",
    HTTP_POST,

    // ===== REQUEST HANDLER =====
    [](AsyncWebServerRequest *request) {

      if (!otaAuthorized) {
        request->send(403, "text/plain", "NOT AUTHORIZED");
        return;
      }

      AsyncWebServerResponse *response =
        request->beginResponse(
          200,
          "text/plain",
          otaReject ? String("FAIL: ") + otaReject : Update.hasError() ? String("FAIL") : String("OK")
        );

      response->addHeader("Connection", "close");
      request->send(response);

      debugLog(LOG_CORE, "[OTA] Finished");

      otaAuthorized = false;
      otaToken = "";

      if (!otaReject) requestRestart();   // відхилений образ не записано — перезапуск ні до чого
    },

    // ===== UPLOAD HANDLER =====
    [](AsyncWebServerRequest *request,
       String filename,
       size_t index,
       uint8_t *data,
       size_t len,
       bool final) {

      if (!otaAuthorized) return;
      otaActivityMs = millis();

      // помилка в поточній сесії — далі не пишемо (раніше кожен шматок давав рядок у лозі)
      static bool otaBroken = false;

      if (index == 0) {
        debugLog(LOG_CORE, "[OTA] Start: %s", filename.c_str());
        otaBroken = false;
        otaReject = nullptr;

        // Попередня заливка обірвалась (зник зв'язок) і лишилась відкритою: без abort()
        // begin() повертає false, а кожен write — «Not Enough Space», і OTA до рестарту неможлива.
        if (Update.isRunning()) {
          Update.abort();
          debugLog(LOG_CORE, "[OTA] Попередню незавершену заливку скасовано");
        }

        // Образ іншого чипа (ESP32 ↔ ESP32-S3) Update.h не відрізняє — після перезапуску вийшла б «цеглина»,
        // яку відновлює лише USB. chip_id — поле заголовка образу esp_image_header_t (байти 12–13)
        if (len >= 16 && data[0] == 0xE9) {
          uint16_t chip = data[12] | (data[13] << 8);
          if (chip != CONFIG_IDF_FIRMWARE_CHIP_ID) {
            debugLog(LOG_CORE, "[OTA] Образ для іншого чипа (chip_id %u, цей — %u) — відхилено",
                     chip, (unsigned)CONFIG_IDF_FIRMWARE_CHIP_ID);
            otaBroken = true;
            otaReject = "образ для іншого чипа (ESP32 / ESP32-S3)";
            return;
          }
        }

        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
           debugLog(LOG_CORE,
             "OTA begin failed: %s",
             Update.errorString());
           otaBroken = true;
        } else {
          fwSignBegin();
        }
      }

      if (otaBroken) return;

      if (!fwSignWrite(data, len)) {
         debugLog(LOG_CORE,
             "OTA failed: %s",
             Update.errorString());
         otaBroken = true;
         Update.abort();
         return;
      }

      if (final) {
        FwSigResult sig = fwSignFinish(securityCfg.allowCustomFw);
        debugLog(LOG_CORE, "[OTA] %s", fwSignResultText(sig));
        if (sig != FWSIG_OK && sig != FWSIG_UNSIGNED) {
          Update.abort();
          otaReject = fwSignResultText(sig);
          return;
        }
        if (Update.end(true)) {
          debugLog(LOG_CORE, "[OTA] Success");
        } else {
           debugLog(LOG_CORE,
             "OTA failed: %s",
             Update.errorString());
        }
      }
    }
  );
}




const char *resetReasonName(esp_reset_reason_t r);   // debug_log.cpp

void apiInfoAsync(AsyncWebServerRequest *req) {
  StaticJsonDocument<384> doc;
  char ip[16];
snprintf(
    ip,
    sizeof(ip),
    "%u.%u.%u.%u",
    WiFi.localIP()[0],
    WiFi.localIP()[1],
    WiFi.localIP()[2],
    WiFi.localIP()[3]);

doc["ip"] = ip;
  
  doc["version"] = FW_VERSION;
  doc["lang"] = uiLang;   // мова сторінок за замовчуванням (WebPages/i18n.js)
  doc["build"] = String(FW_BUILD_DATE);

  // ключа погоди тут більше немає: /api/info читається без PIN, сторінка бере Open-Meteo без ключа
  doc["lat"]=lat;
  doc["lon"]=lng;
  doc["alerts"] = notifyActiveCount();   // тривог, що тривають, — червона цифра на дзвонику
  doc["battLow"] = battMonLowCount();   // датчиків з батареєю нижче порогу — червона батарейка на головній
  // час роботи без перезапуску і причина останнього — перевірка «доби без перезапусків» одним запитом
  doc["uptime"] = (uint32_t)(esp_timer_get_time() / 1000000ULL);
  doc["reset"] = resetReasonName(esp_reset_reason());
  
  String out;
  serializeJson(doc, out);

  req->send(200, "application/json", out);
}

// Список файлів віддається сторінками: одна сторінка — мала відповідь у heap
#define FS_LIST_LIMIT_DEFAULT 20
#define FS_LIST_LIMIT_MAX     25
#define FS_PATH_MAX_LEN       128

// Спільна перевірка шляху для всіх /api/fs/*
static bool fsBadPath(const String& path) {
  return isBadPath(path)
      || path.indexOf('\\') >= 0
      || path.length() > FS_PATH_MAX_LEN;
}

// Параметр запиту → абсолютний шлях у файловій системі ("name" і "/sub/name" однаково валідні)
// Останнє /api/fs/upload не записалось повністю — відповідь 500 замість «OK» (обробник файлу → обробник запиту)
static volatile bool fsUploadFailed = false;

// Тимчасовий файл завантаження — коротке ім'я в тій самій теці: образ LittleFS від mklittlefs обмежує ім'я
// 32 символами, і «NOTIFY_BOILER_PRESSURE_LOW.wav.upl» (34) не відкривався (13.12)
static String uploadTmp(const String& path) {
  return path.substring(0, path.lastIndexOf('/') + 1) + "~upload.upl";
}

static String fsAbsPath(const String& value) {
  String path = value;
  if (!path.startsWith("/")) path = "/" + path;
  while (path.length() > 1 && path.endsWith("/")) {
    path.remove(path.length() - 1);
  }
  return path;
}

// Тип вмісту для перегляду файлу у вкладці (download?inline=1)
static const char* fsContentType(const String& path) {
  if (path.endsWith(".html")) return "text/html";
  if (path.endsWith(".css"))  return "text/css";
  if (path.endsWith(".json")) return "application/json";
  if (path.endsWith(".csv"))  return "text/plain; charset=utf-8";
  if (path.endsWith(".txt"))  return "text/plain; charset=utf-8";
  if (path.endsWith(".wav"))  return "audio/wav";
  return "application/octet-stream";
}

static void fsPrintJsonString(Print& out, const char* s) {
  out.print('"');
  for (; s && *s; s++) {
    if ((uint8_t)*s < 0x20) continue;
    if (*s == '"' || *s == '\\') out.print('\\');
    out.print(*s);
  }
  out.print('"');
}

void setupftp()
{

  // GET /api/fs/list?dir=/&offset=0&limit=20
  // → {"dir":"/","offset":0,"files":[{name,size,dir}],"more":true}
  server.on("/api/fs/list", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!checkUiAuth(request)) return;   // відповідь уже надіслано в checkUiAuth()

    String dir = "/";
    if (request->hasParam("dir")) {
      dir = fsAbsPath(request->getParam("dir")->value());
    }
    if (fsBadPath(dir)) {
      request->send(400, "application/json", "{\"error\":\"Bad path\"}");
      return;
    }

    uint32_t offset = 0;
    if (request->hasParam("offset")) {
      offset = strtoul(request->getParam("offset")->value().c_str(), nullptr, 10);
    }

    uint32_t limit = FS_LIST_LIMIT_DEFAULT;
    if (request->hasParam("limit")) {
      long v = request->getParam("limit")->value().toInt();
      if (v > 0) limit = v;
    }
    if (limit > FS_LIST_LIMIT_MAX) limit = FS_LIST_LIMIT_MAX;

    {
      File root = LittleFS.open(dir);
      bool ok = root && root.isDirectory();
      if (root) root.close();
      if (!ok) {
        if (dir == "/") request->send(500, "application/json", "{\"error\":\"FS open failed\"}");
        else            request->send(404, "application/json", "{\"error\":\"Dir not found\"}");
        return;
      }
    }

    // Пишемо JSON поелементно — без JsonDocument, щоб не було ліміту на кількість файлів.
    // Через sendJsonStream: буфер наперед за розміром попередньої відповіді, перевірка пам'яті, не більше
    // двох потоків одночасно. Раніше AsyncResponseStream ріс на кожному print — часті запити списку
    // (06.12, скрипт у циклі) роздробили heap до блоку ~2 КБ, і мережа лежала 19 хв
    static size_t sizeHint = 2048;
    sendJsonStream(request, sizeHint, [&](Print& res) -> bool {
      File root = LittleFS.open(dir);
      if (!root) return false;

      res.print("{\"dir\":");
      fsPrintJsonString(res, dir.c_str());
      res.print(",\"offset\":");
      res.print(offset);
      res.print(",\"files\":[");

      uint32_t index = 0;
      uint32_t sent  = 0;
      bool     more  = false;

      File file = root.openNextFile();
      while (file) {

        if (index >= offset) {

          if (sent >= limit) {          // є ще записи за межами сторінки
            more = true;
            file.close();
            break;
          }

          // залежно від версії ядра name() може містити повний шлях
          const char* name  = file.name();
          const char* slash = name ? strrchr(name, '/') : nullptr;
          if (slash) name = slash + 1;

          if (sent) res.print(",");
          res.print("{\"name\":");
          fsPrintJsonString(res, name);
          res.print(",\"size\":");
          res.print((uint32_t)file.size());
          res.print(",\"dir\":");
          res.print(file.isDirectory() ? "true" : "false");
          res.print("}");
          sent++;
        }

        index++;
        file.close();
        file = root.openNextFile();
      }

      root.close();

      res.print("],\"more\":");
      res.print(more ? "true" : "false");
      res.print("}");
      return true;
    });
  });




// Звуки сповіщень для картки застосунку (application.html відкривається без токена, як і
// збереження застосунків): лише імена *.wav з /audio і програвання одного з них
  // GET /api/audio/list → {"files":["BOOT.wav",…]}
  server.on("/api/audio/list", HTTP_GET, [](AsyncWebServerRequest *request) {
    File root = LittleFS.open(SD_DIR_AUDIO);
    if (!root || !root.isDirectory()) {
      if (root) root.close();
      sendCors(request, 200, "application/json", "{\"files\":[]}");
      return;
    }
    root.close();
    static size_t sizeHint = 1024;   // буфер наперед і перевірка пам'яті — як у /api/fs/list
    sendJsonStream(request, sizeHint, [](Print& res) -> bool {
      File root = LittleFS.open(SD_DIR_AUDIO);
      if (!root) return false;
      res.print("{\"files\":[");
      uint32_t sent = 0;
      for (File f = root.openNextFile(); f && sent < 100; f = root.openNextFile()) {
        const char* name = f.name();
        const char* slash = name ? strrchr(name, '/') : nullptr;
        if (slash) name = slash + 1;
        size_t n = name ? strlen(name) : 0;
        if (!f.isDirectory() && n > 4 && !strcasecmp(name + n - 4, ".wav")) {
          if (sent++) res.print(",");
          fsPrintJsonString(res, name);
        }
        f.close();
      }
      root.close();
      res.print("]}");
      return true;
    });
  });

  // POST /api/audio/play?file=NAME.wav[&vol=0..100] — програти на контролері: перевірка звуку з картки,
  // пробна гучність зі сторінки «Налаштування» (vol), сповіщення з іншого контролера (без vol — своя гучність)
  server.on("/api/audio/play", HTTP_POST, [](AsyncWebServerRequest *request) {
    String name = request->hasParam("file") ? request->getParam("file")->value() : "";
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    if (name.length() < 5 || name.length() >= 48 || isBadPath(name) || !name.endsWith(".wav")) {
      request->send(400, "application/json", "{\"error\":\"Bad file\"}");
      return;
    }
    int vol = request->hasParam("vol") ? constrain(request->getParam("vol")->value().toInt(), 0, 100) : -1;
    audioRequestPlay(name.c_str(), vol);
    request->send(200, "application/json", "{\"ok\":true}");
  });

server.on("/api/fs/download", HTTP_GET, [](AsyncWebServerRequest *req) {
  if (!checkUiAuth(req)) return;   // відповідь уже надіслано в checkUiAuth()

  if (!req->hasParam("file")) {
    req->send(400, "text/plain", "Missing file");
    return;
  }

  String path = fsAbsPath(req->getParam("file")->value());
  if (fsBadPath(path)) {
    req->send(400, "text/plain", "Bad path");
    return;
  }
  // inline=1 — показати у вкладці з типом за розширенням, інакше — завантажити.
  // Через чергу web_static (по одному файлу, порціями зі статичного буфера): request->send(LittleFS, …)
  // тримав буфер на кожну відповідь і йшов повз чергу — великий лог разом зі сторінкою добивав heap
  if (!sendSdFile(req, path, req->hasParam("inline") ? fsContentType(path) : "application/octet-stream"))
    req->send(404, "text/plain", "Not found");
});

server.on("/api/fs/delete", HTTP_POST, [](AsyncWebServerRequest *req) {
  if (!checkUiAuth(req)) return;   // відповідь уже надіслано в checkUiAuth()

  if (!req->hasParam("file", true)) {
    req->send(400, "text/plain", "Missing file");
    return;
  }

  String path = fsAbsPath(req->getParam("file", true)->value());
  if (fsBadPath(path)) {
    req->send(400, "text/plain", "Bad path");
    return;
  }
  // не видаляємо файл, поки його читає або пише інша задача
  SdLock sdGuard;
  if (!sdGuard) {
    req->send(503, "text/plain", "SD busy");
    return;
  }

  if (!LittleFS.exists(path)) {
    req->send(404, "application/json", "{\"ok\":false,\"error\":\"Файл не знайдено\"}");
    return;
  }

  // Раніше результат LittleFS.remove не перевірявся: збій видалення відповідав ok,
  // і ftp.html мовчки лишав файл. LittleFS.remove причини не каже — повторюємо через
  // VFS (точка монтування — FS_MOUNT), щоб отримати errno для журналу.
  if (!LittleFS.remove(path)) {
    errno = 0;
    int rc = unlink((String(FS_MOUNT) + path).c_str());
    int err = errno;

    if (rc != 0 || LittleFS.exists(path)) {
      debugLog(LOG_CORE, "[FS] Не вдалося видалити %s: errno=%d (%s)",
               path.c_str(), err, strerror(err));

      char msg[160];
      snprintf(msg, sizeof(msg),
               "{\"ok\":false,\"error\":\"Не вдалося видалити: errno %d (%s)\"}",
               err, strerror(err));
      req->send(500, "application/json", msg);
      return;
    }

    debugLog(LOG_CORE, "[FS] %s видалено з другої спроби (unlink)", path.c_str());
  }

  req->send(200, "application/json", "{\"ok\":true}");
});

// POST /api/fs/upload?dir=/sub — файл кладеться в теку dir (типово корінь)
server.on(
  "/api/fs/upload",
  HTTP_POST,
  [](AsyncWebServerRequest *request) {

    if (!checkUiAuth(request)) return;   // відповідь уже надіслано в checkUiAuth()

    if (request->hasParam("dir") &&
        fsBadPath(fsAbsPath(request->getParam("dir")->value()))) {
      request->send(400, "text/plain", "Bad path");
      return;
    }

    // відповідь — після всього тіла запиту: обробник файлу вже знає, чи вдався запис
    if (fsUploadFailed) request->send(500, "text/plain", "WRITE_FAIL");
    else                request->send(200, "text/plain", "OK");
  },
  [](AsyncWebServerRequest *request,
     String filename,
     size_t index,
     uint8_t *data,
     size_t len,
     bool final) {

    static File f;
    static String uploadPath;
    static size_t upWritten = 0;     // скільки байтів справді записано
    static size_t upExpect  = 0;     // з якого index має прийти наступний шматок
    static bool   upFail    = false; // збій: робочий файл не замінюємо, відповідь — 500

    if (!index) {
      f = File();
      uploadPath = "";
      upWritten = 0;
      upExpect = 0;
      upFail = false;
      fsUploadFailed = false;

      String dir = "/";
      if (request->hasParam("dir")) {
        dir = fsAbsPath(request->getParam("dir")->value());
      }
      if (filename.startsWith("/")) filename.remove(0, 1);
      String path = dir;
      if (path != "/") path += "/";
      path += filename;

      // без токена або з поганим шляхом файл не відкриваємо — дані відкидаються
      bool tokenOk = uiToken.length() > 0 &&
                     request->hasParam("token") &&
                     request->getParam("token")->value() == uiToken;

      if (tokenOk && !fsBadPath(path)) {
        // тека ще не існує (напр. /web/i18n, /audio/en) — створюємо один рівень
        if (dir != "/" && !LittleFS.exists(dir)) LittleFS.mkdir(dir);
        uploadPath = path;
        f = LittleFS.open(uploadTmp(path), FILE_WRITE);
        if (!f) {
          upFail = true;
          debugLog(LOG_CORE, "[FS] upload %s: не відкрився тимчасовий файл", path.c_str());
        }
      }
    }

    // Запис перевіряємо: раніше write() без перевірки, і великі файли (06.12: від ~30 КБ) лягали у флеш
    // обрізаними до кратного 4096, а у відповідь ішло «OK» — сторінки на контролері ламались
    if (f && !upFail) {
      if (index != upExpect) {
        upFail = true;
        debugLog(LOG_CORE, "[FS] upload %s: пропуск даних, index %u замість %u",
                 uploadPath.c_str(), (unsigned)index, (unsigned)upExpect);
      } else {
        size_t w = f.write(data, len);
        upWritten += w;
        upExpect = index + len;
        if (w != len) {
          upFail = true;
          debugLog(LOG_CORE, "[FS] upload %s: записано %u з %u на %u (heap %u / %u)",
                   uploadPath.c_str(), (unsigned)w, (unsigned)len, (unsigned)index,
                   ESP.getFreeHeap(), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        }
      }
    }

    // тимчасовий файл не відкрився (довге ім'я, повна пам'ять) або запит без токена — це не «OK»
    if (final && !f) {
      fsUploadFailed = true;
      uploadPath = "";
    }

    if (final && f) {
      f.flush();
      size_t onCard = f.size();
      f.close();
      if (!upFail && onCard != upWritten) {
        upFail = true;
        debugLog(LOG_CORE, "[FS] upload %s: записано %u з %u", uploadPath.c_str(),
                 (unsigned)onCard, (unsigned)upWritten);
      }
      String tmp = uploadTmp(uploadPath);
      if (upFail) {
        LittleFS.remove(tmp);
      } else if (!sdReplaceFile(tmp.c_str(), uploadPath.c_str())) {
        upFail = true;
        LittleFS.remove(tmp);                   // заміна не вдалась — тимчасовий файл не лишаємо
      }
      debugLog(LOG_CORE, "[FS] upload %s: %u Б — %s", uploadPath.c_str(), (unsigned)upWritten,
               upFail ? "ПОМИЛКА, файл не замінено" : "OK");
      fsUploadFailed = upFail;
      uploadPath = "";
    }
  }
);

  
}

bool checkUiAuth(AsyncWebServerRequest *request) {

  if (!request->hasParam("token")) {
    request->send(401, "text/plain", "NO TOKEN");
    return false;
  }

  // до першого входу uiToken порожній — порожній token не має проходити
  if (uiToken.length() == 0 ||
      request->getParam("token")->value() != uiToken) {
    request->send(403, "text/plain", "BAD TOKEN");
    return false;
  }
  return true;
}

bool isForbiddenFile(const String& path) {
  return path.endsWith(".json")
      || path.endsWith(".cfg")
      || path.endsWith(".ini");
}

bool isBadPath(const String& path) {
  return path.indexOf("..") >= 0;
}

bool staticGuard(AsyncWebServerRequest *request) {

  String path = request->url();

  // 🔐 directory traversal
  if (isBadPath(path)) {
    return false;
  }

  // словники мов сторінок (/web/i18n/*.json, WebPages/i18n.js) — єдині .json, які віддаємо як статику
  if (path.startsWith("/i18n/") && path.endsWith(".json") && path.indexOf('/', 6) < 0) {
    return true;
  }

  // 🔐 заборона чутливих файлів
  if (isForbiddenFile(path)) {
    return false;
  }

  return true; // дозволити
}

void setupControlApi() {

  server.on(
    "/api/control",
    HTTP_POST,
    [](AsyncWebServerRequest *request) {},
    NULL,
    [](AsyncWebServerRequest *request,
       uint8_t *data,
       size_t len,
       size_t index,
       size_t total) {

      static String body;

      if (index == 0) {
        body = "";
        body.reserve(total);
      }

      body += (char*)data;
      if (index + len != total) return;

      // ===== JSON =====
      StaticJsonDocument<128> doc;
      if (deserializeJson(doc, body)) {
        request->send(400, "text/plain", "BAD JSON");
        return;
      }

      String device = doc["device"] | "";
      String action = doc["action"] | "";

      if (device.isEmpty() || action.isEmpty()) {
        request->send(400, "text/plain", "BAD ARGS");
        return;
      }

      // ===== 🔐 ЗАХИСТ КРИТИЧНИХ ДІЙ =====
      if (device == "generator") {
        if (!checkUiAuth(request)) {
          return;   // ❗ send вже був у checkUiAuth()
        }
      }
      // ===== 📥 СТАВИМО В ЧЕРГУ =====
      QRemoteCommand(device.c_str(), action.c_str());

      request->send(202, "text/plain", "QUEUED");
    }
  );
}


bool isInternetAvailable() {
    WiFiClient client;
    // спробуємо підключитись до Google DNS
    return client.connect("8.8.8.8", 53);
}





void setupDeviceTypesApi() {
  server.on("/api/device-types", HTTP_GET,
    [](AsyncWebServerRequest *request) {

      File f = LittleFS.open("/device_types.json", FILE_READ);
      if (!f) {
        request->send(500, "text/plain", "File not found");
        return;
      }

      AsyncWebServerResponse *response =
        request->beginResponse(f, "application/json");

      request->send(response);
    });
}

void handleGetSettings(AsyncWebServerRequest *request)
{
    if (!LittleFS.exists("/settings.json"))
    {
        request->send(
            404,
            "application/json",
            "{\"error\":\"not found\"}"
        );

        return;
    }

    request->send(
        LittleFS,
        "/settings.json",
        "application/json"
    );
}

// Токен входу за PIN у ?token= — для обробників тіла запиту: checkUiAuth() шле відповідь сам,
// а тіло приходить шматками; перевіряємо на першому шматку, решту при відмові пропускаємо
static bool bodyTokenOk(AsyncWebServerRequest *request)
{
    return uiToken.length() > 0 &&
           request->hasParam("token") &&
           request->getParam("token")->value() == uiToken;
}

// Налаштування — лише після входу за PIN: інакше будь-хто в мережі міг змінити, напр., ім'я в мережі
void handleSaveSettings(
    AsyncWebServerRequest *request,
    uint8_t *data,
    size_t len,
    size_t index,
    size_t total)
{
    static File f;
    static bool authOk = false;

    if (index == 0)
    {
        authOk = bodyTokenOk(request);
        if (!authOk)
        {
            request->send(401, "application/json", "{\"error\":\"unauthorized\"}");
            return;
        }

        f = LittleFS.open(
            "/settings_w.tmp",
            FILE_WRITE);

        if (!f)
        {
            request->send(
                500,
                "application/json",
                "{\"error\":\"open failed\"}");

            return;
        }
    }

    if (!authOk || !f) return;
    f.write(data, len);

    if (index + len == total)
    {
        f.close();

        if (!sdReplaceFile("/settings_w.tmp", "/settings.json"))
        {
            request->send(
                500,
                "application/json",
                "{\"error\":\"save failed\"}");
            return;
        }

        loadSettings();
        request->send(
            200,
            "application/json",
            "{\"ok\":true}");
    }
}

void applicationSetup()
{
  server.on("/api/application/config", HTTP_GET, [](AsyncWebServerRequest *req){

  int id = req->getParam("id")->value().toInt();

  StaticJsonDocument<2048> doc;

  File f = LittleFS.open("/dataconfig.json");
  deserializeJson(doc, f);
  f.close();

  JsonObject s = doc["statuses"][id];

  String out;
  serializeJson(s, out);

  req->send(200, "application/json", out);
});
}

void saveApplication()
{
  server.on("/api/application/config", HTTP_POST,
[](AsyncWebServerRequest *req){},
NULL,
[](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t, size_t){

  StaticJsonDocument<1024> upd;
  deserializeJson(upd, data);

  int id = upd["id"];

  StaticJsonDocument<4096> doc;

  File f = LittleFS.open("/dataconfig.json");
  deserializeJson(doc, f);
  f.close();

  JsonObject s = doc["statuses"][id];

  // базові поля
s["name"] = upd["name"];
s["retention_time"] = upd["retention_time"];
s["notification_day"] = upd["notification_day"];
s["notification_night"] = upd["notification_night"];

// limits
s.remove("limits");

JsonArray limits = s.createNestedArray("limits");

for (JsonObject l : upd["limits"].as<JsonArray>()) {
  JsonObject nl = limits.createNestedObject();

  nl["type"]  = l["type"];
  nl["value"] = l["value"];
  nl["icon"]  = l["icon"];
  nl["text"]  = l["text"];
  nl["sound"]  = l["sound"];
}

  f = LittleFS.open("/dataconfig.tmp", FILE_WRITE);
  serializeJsonPretty(doc, f);
  f.close();

  sdReplaceFile("/dataconfig.tmp", "/dataconfig.json");

  req->send(200, "text/plain", "OK");
});
}

void setupRemoteControllersAPI()
{
  server.on("/api/controllers", HTTP_GET, [](AsyncWebServerRequest* request)
  {
    if (!sendSdFile(request, "/controllers.json", "application/json"))
      request->send(200, "application/json", "{\"controllers\":[]}");
  });

  server.on("/api/controllers", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL, handleSaveControllers);
}

// ===== Набір іконок «Мої» (application.html → iconpicker.js) =====
// GET — /icons.json, а немає файлу — {"icons":null}: сторінка бере свій типовий набір.
// POST — увесь набір {"icons":[{"c":"fire","n":"Вогонь, котел"},…]}: потоком у tmp (до 16 КБ),
// перевірка синтаксису без розбору в пам'ять (фільтр нічого не лишає — документ малий за будь-якого
// розміру), заміна через sdReplaceFile під SdLock. Без PIN — як і збереження застосунків на тій самій сторінці.
static const char*  ICONS_FILE = "/icons.json";
static const char*  ICONS_TMP  = "/icons.tmp";
static const size_t ICONS_MAX  = 16384;

static void handleSaveIcons(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
{
    static File f;
    static bool fail = false;

    if (index == 0)
    {
        fail = false;
        if (f) f.close();                       // попередній запит обірвався посередині
        if (total > ICONS_MAX)
        {
            fail = true;
            request->send(413, "application/json", "{\"error\":\"too large\"}");
            return;
        }
        f = LittleFS.open(ICONS_TMP, FILE_WRITE);
        if (!f)
        {
            fail = true;
            request->send(500, "application/json", "{\"error\":\"open failed\"}");
            return;
        }
    }

    if (fail || !f) return;
    if (f.write(data, len) != len)
    {
        f.close();
        fail = true;
        request->send(500, "application/json", "{\"error\":\"write failed\"}");
        return;
    }
    if (index + len != total) return;
    f.close();

    bool ok = false;
    File r = LittleFS.open(ICONS_TMP, FILE_READ);
    if (r)
    {
        StaticJsonDocument<16> filter;
        filter["-"] = true;
        StaticJsonDocument<64> doc;
        ok = !deserializeJson(doc, r, DeserializationOption::Filter(filter));
        r.close();
    }
    if (!ok)
    {
        LittleFS.remove(ICONS_TMP);
        request->send(400, "application/json", "{\"error\":\"bad json\"}");
        return;
    }

    SdLock lock(200);
    if (!lock)
    {
        request->send(503, "application/json", "{\"error\":\"BUSY\"}");
        return;
    }
    if (!sdReplaceFile(ICONS_TMP, ICONS_FILE))
    {
        request->send(500, "application/json", "{\"error\":\"save failed\"}");
        return;
    }
    debugLog(LOG_CORE, "[WEB] icons: набір збережено (%u Б)", (unsigned)total);
    request->send(200, "application/json", "{\"success\":true}");
}

void setupIconsAPI()
{
    server.on("/api/icons", HTTP_GET, [](AsyncWebServerRequest* request)
    {
        if (!sendSdFile(request, ICONS_FILE, "application/json"))
            request->send(200, "application/json", "{\"icons\":null}");
    });

    server.on("/api/icons", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL, handleSaveIcons);
}


void handleSaveControllers(
    AsyncWebServerRequest *request,
    uint8_t *data,
    size_t len,
    size_t index,
    size_t total)
{
    static File f;
    static bool authOk = false;

    // відкриваємо файл на початку передачі (лише з токеном входу: uiAuthorized — після будь-чийого входу)
    if (index == 0)
    {
        authOk = bodyTokenOk(request);
        if (!authOk)
        {
            request->send(401, "application/json", "{\"error\":\"unauthorized\"}");
            return;
        }

        f = LittleFS.open(
            "/controllers.tmp",
            FILE_WRITE);

        if (!f)
        {
            request->send(
                500,
                "application/json",
                "{\"error\":\"open failed\"}");

            return;
        }
    }

    // пишемо chunk
    if (!authOk || !f) return;
    f.write(data, len);

    // завершення передачі
    if (index + len == total)
    {
        f.close();

        corsMarkDirty();
        if (!sdReplaceFile("/controllers.tmp", "/controllers.json"))
        {
            request->send(
                500,
                "application/json",
                "{\"error\":\"save failed\"}");
            return;
        }

        request->send(
            200,
            "application/json",
            "{\"success\":true}");
    }
}
