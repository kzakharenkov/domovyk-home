// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <errno.h>
#include <unistd.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include "mdns.h"          // mdns_hostname_set — зміна імені після перевірки конфлікту
#include <SD.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Update.h>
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
#define LOGS_CHUNK         2048   // байт за одне читання SD
#define LOGS_PAGE_DEFAULT  16384  // сторінка журналу /api/log/page
#define LOGS_PAGE_MAX      32768
#define LOGS_PAGE_BUSY_MS  15000  // запас, якщо onDisconnect не прийде
#define DEBUG_LOG_PATH     SD_DIR_LOGS "/debug.csv"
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

// Ім'я в мережі: name — з налаштувань (id 5, типово «domovyk»). Якщо в мережі вже є такий
// (другий контролер), беремо name-2, name-3… і зберігаємо в settings.json, щоб ім'я не стрибало.
// Поки питаємо мережу, оголошуємо себе службовим ім'ям — інакше відповіли б самі собі.
bool startMDNS(const char* name) {
  char probe[24];
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(probe, sizeof(probe), "domovyk-probe-%02x%02x", mac[4], mac[5]);

  if (!MDNS.begin(probe)) {
    debugLog(LOG_CORE, "[mDNS] Failed");
    return false;
  }

  char chosen[33];
  strlcpy(chosen, name, sizeof(chosen));
  for (int n = 2; n <= 9; n++) {
    IPAddress other = MDNS.queryHost(chosen, 1500);
    if (other == IPAddress() || other == WiFi.localIP()) break;   // вільне (або це ми)
    debugLog(LOG_CORE, "[mDNS] %s.local уже зайняте (%s)", chosen, other.toString().c_str());
    snprintf(chosen, sizeof(chosen), "%.29s-%d", name, n);
  }

  if (mdns_hostname_set(chosen) != ESP_OK) {
    debugLog(LOG_CORE, "[mDNS] не вдалося задати ім'я %s", chosen);
    return false;
  }

  if (strcmp(chosen, mdnsHostname)) {
    strlcpy(mdnsHostname, chosen, sizeof(mdnsHostname));
    debugLog(LOG_CORE, "[mDNS] ім'я змінено на %s — %s", chosen,
             saveMdnsName(chosen) ? "збережено в налаштуваннях" : "НЕ збережено");
  }
  debugLog(LOG_CORE, "[mDNS] http://%s.local", chosen);
  return true;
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

  /* ===== API ===== */

  server.on("/api/info", HTTP_GET, [](AsyncWebServerRequest *req) {
    apiInfoAsync(req);
  });

  setupOTAAsync();
  setupRestApi();   // /api/data та /api/rest/* (extdata.cpp)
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
  setupMemoryApi();
  setupRemoteControllersAPI();
  
server.on( "/api/settings", HTTP_GET, handleGetSettings);
server.on("/api/settings", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL, handleSaveSettings);  
  /* ===== ROOT ===== */
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {

  if (wifiClientBusy)   
  {req->send(429);
    return;
  }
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

      File f = SD.open(path, FILE_READ);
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

        File f = SD.open(path, FILE_READ);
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
  // Межі сторінки — заголовки X-Log-Start / X-Log-End / X-Log-Size; рядки, розрізані межею,
  // дорізає сторінка. Одночасно — лише один запит (інакше 503 BUSY).
  server.on("/api/log/page", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!checkUiAuth(request)) return;
    static volatile uint32_t busySince = 0;            // 0 — вільно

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

      File f = SD.open(DEBUG_LOG_PATH, FILE_READ);
      if (f) { fileSize = f.size(); f.close(); }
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
      [start, len](uint8_t* buf, size_t maxLen, size_t index) -> size_t
      {
        if (index >= len) { busySince = 0; return 0; }

        SdLock sdGuard(LOGS_CHUNK_LOCK_MS);
        if (!sdGuard) return RESPONSE_TRY_AGAIN;

        File f = SD.open(DEBUG_LOG_PATH, FILE_READ);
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

  // корінь сайту — тека /web на картці; конфіги з кореня SD статикою не віддаються
   server.serveStatic("/", SD, SD_DIR_WEB "/")
  .setCacheControl("max-age=600")
  .setFilter(staticGuard);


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
      request->send(400, "text/plain", "BAD JSON");
      return;
    }

    // PIN ще не задано — вхід не відкриваємо: спершу /api/auth/setpin
    if (securityCfg.otaPin.isEmpty()) {
      request->send(409, "text/plain", "NO_PIN");
      return;
    }

    if (doc["pin"].as<String>() != securityCfg.otaPin) {   // uiPin з SD
      request->send(401, "text/plain", "FAIL");
      return;
    }

    uiToken = String(random(100000, 999999));
    uiAuthorized = true;

    debugLog(LOG_CORE, "Вхід в інтерфейс за PIN");   // сам токен у журнал не пишемо: журнал читається без PIN
    
    request->send(200, "text/plain", uiToken);
  }
);

server.on("/ftp.html", HTTP_GET, [](AsyncWebServerRequest *request) {
  if (!checkUiAuth(request)) return;

  request->send(SD, SD_DIR_WEB "/ftp.html", "text/html");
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
          Update.hasError() ? "FAIL" : "OK"
        );

      response->addHeader("Connection", "close");
      request->send(response);

      debugLog(LOG_CORE, "[OTA] Finished");

      otaAuthorized = false;
      otaToken = "";

      requestRestart();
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

        // Попередня заливка обірвалась (зник зв'язок) і лишилась відкритою: без abort()
        // begin() повертає false, а кожен write — «Not Enough Space», і OTA до рестарту неможлива.
        if (Update.isRunning()) {
          Update.abort();
          debugLog(LOG_CORE, "[OTA] Попередню незавершену заливку скасовано");
        }

        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
           debugLog(LOG_CORE,
             "OTA begin failed: %s",
             Update.errorString());
           otaBroken = true;
        }
      }

      if (otaBroken) return;

      if (Update.write(data, len) != len) {
         debugLog(LOG_CORE,
             "OTA failed: %s",
             Update.errorString());
         otaBroken = true;
         Update.abort();
         return;
      }

      if (final) {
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




void apiInfoAsync(AsyncWebServerRequest *req) {
  StaticJsonDocument<256> doc;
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
  
  String out;
  serializeJson(doc, out);

  req->send(200, "application/json", out);
}

// Список файлів віддається сторінками: одна сторінка — мала відповідь у heap
#define FS_LIST_LIMIT_DEFAULT 20
#define FS_LIST_LIMIT_MAX     25
#define FS_LIST_MIN_HEAP      8192
#define FS_PATH_MAX_LEN       128

// Спільна перевірка шляху для всіх /api/fs/*
static bool fsBadPath(const String& path) {
  return isBadPath(path)
      || path.indexOf('\\') >= 0
      || path.length() > FS_PATH_MAX_LEN;
}

// Параметр запиту → абсолютний шлях на SD ("name" і "/sub/name" однаково валідні)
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

    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < FS_LIST_MIN_HEAP) {
      request->send(503, "application/json", "{\"error\":\"Low memory\"}");
      return;
    }

    File root = SD.open(dir);
    if (!root || !root.isDirectory()) {
      if (root) root.close();
      if (dir == "/") request->send(500, "application/json", "{\"error\":\"SD open failed\"}");
      else            request->send(404, "application/json", "{\"error\":\"Dir not found\"}");
      return;
    }

    // Пишемо JSON поелементно — без JsonDocument, щоб не було ліміту на кількість файлів
    AsyncResponseStream *res = request->beginResponseStream("application/json");
    res->print("{\"dir\":");
    fsPrintJsonString(*res, dir.c_str());
    res->print(",\"offset\":");
    res->print(offset);
    res->print(",\"files\":[");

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

        if (sent) res->print(",");
        res->print("{\"name\":");
        fsPrintJsonString(*res, name);
        res->print(",\"size\":");
        res->print((uint32_t)file.size());
        res->print(",\"dir\":");
        res->print(file.isDirectory() ? "true" : "false");
        res->print("}");
        sent++;
      }

      index++;
      file.close();
      file = root.openNextFile();
    }

    root.close();

    res->print("],\"more\":");
    res->print(more ? "true" : "false");
    res->print("}");
    request->send(res);
  });




// Звуки сповіщень для картки застосунку (application.html відкривається без токена, як і
// збереження застосунків): лише імена *.wav з /audio і програвання одного з них
  // GET /api/audio/list → {"files":["BOOT.wav",…]}
  server.on("/api/audio/list", HTTP_GET, [](AsyncWebServerRequest *request) {
    File root = SD.open(SD_DIR_AUDIO);
    if (!root || !root.isDirectory()) {
      if (root) root.close();
      request->send(200, "application/json", "{\"files\":[]}");
      return;
    }
    AsyncResponseStream *res = request->beginResponseStream("application/json");
    res->print("{\"files\":[");
    uint32_t sent = 0;
    for (File f = root.openNextFile(); f && sent < 100; f = root.openNextFile()) {
      const char* name = f.name();
      const char* slash = name ? strrchr(name, '/') : nullptr;
      if (slash) name = slash + 1;
      size_t n = name ? strlen(name) : 0;
      if (!f.isDirectory() && n > 4 && !strcasecmp(name + n - 4, ".wav")) {
        if (sent++) res->print(",");
        fsPrintJsonString(*res, name);
      }
      f.close();
    }
    root.close();
    res->print("]}");
    request->send(res);
  });

  // POST /api/audio/play?file=NAME.wav — програти на контролері (перевірка звуку з картки)
  server.on("/api/audio/play", HTTP_POST, [](AsyncWebServerRequest *request) {
    String name = request->hasParam("file") ? request->getParam("file")->value() : "";
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    if (name.length() < 5 || name.length() >= 48 || isBadPath(name) || !name.endsWith(".wav")) {
      request->send(400, "application/json", "{\"error\":\"Bad file\"}");
      return;
    }
    audioRequestPlay(name.c_str());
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
  if (!SD.exists(path)) {
    req->send(404, "text/plain", "Not found");
    return;
  }

  // inline=1 — показати у вкладці з типом за розширенням, інакше — завантажити
  req->send(SD, path,
            req->hasParam("inline") ? fsContentType(path) : "application/octet-stream");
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

  if (!SD.exists(path)) {
    req->send(404, "application/json", "{\"ok\":false,\"error\":\"Файл не знайдено\"}");
    return;
  }

  // Раніше результат SD.remove не перевірявся: збій видалення відповідав ok,
  // і ftp.html мовчки лишав файл. SD.remove причини не каже — повторюємо через
  // VFS (точка монтування SD — "/sd"), щоб отримати errno для журналу.
  if (!SD.remove(path)) {
    errno = 0;
    int rc = unlink((String("/sd") + path).c_str());
    int err = errno;

    if (rc != 0 || SD.exists(path)) {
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

    request->send(200, "text/plain", "OK");
  },
  [](AsyncWebServerRequest *request,
     String filename,
     size_t index,
     uint8_t *data,
     size_t len,
     bool final) {

    static File f;
    static String uploadPath;

    if (!index) {
      f = File();
      uploadPath = "";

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
        if (dir != "/" && !SD.exists(dir)) SD.mkdir(dir);
        uploadPath = path;
        f = SD.open(path + ".upl", FILE_WRITE);
      }
    }

    if (f) f.write(data, len);

    if (final && f) {
      f.close();
      sdReplaceFile((uploadPath + ".upl").c_str(), uploadPath.c_str());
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

      File f = SD.open("/device_types.json", FILE_READ);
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
    if (!SD.exists("/settings.json"))
    {
        request->send(
            404,
            "application/json",
            "{\"error\":\"not found\"}"
        );

        return;
    }

    request->send(
        SD,
        "/settings.json",
        "application/json"
    );
}

void handleSaveSettings(
    AsyncWebServerRequest *request,
    uint8_t *data,
    size_t len,
    size_t index,
    size_t total)
{
    static File f;

    if (index == 0)
    {
        f = SD.open(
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

  File f = SD.open("/dataconfig.json");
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

  File f = SD.open("/dataconfig.json");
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

  f = SD.open("/dataconfig.tmp", FILE_WRITE);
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
    if (!SD.exists("/controllers.json"))
    {
      request->send(200, "application/json", "{\"controllers\":[]}");
      return;
    }

    request->send(SD, "/controllers.json", "application/json");
  });

  server.on("/api/controllers", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL, handleSaveControllers);
}


void handleSaveControllers(
    AsyncWebServerRequest *request,
    uint8_t *data,
    size_t len,
    size_t index,
    size_t total)
{
    static File f;

    if (!uiAuthorized)
    {
        request->send(
            401,
            "application/json",
            "{\"error\":\"unauthorized\"}");
        return;
    }

    // відкриваємо файл на початку передачі
    if (index == 0)
    {
        f = SD.open(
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
    f.write(data, len);

    // завершення передачі
    if (index + len == total)
    {
        f.close();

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
