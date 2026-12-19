// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "io.h"
#include <Arduino.h>
#include "cloudsync.h"
#include <WiFi.h>
#include "version.h"
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include "securityApi.h"
#include "core.h"
#include "esp_heap_caps.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ESP_SSLClient.h> // Подключаем альтернативный SSL https://github.com/mobizt/ESP_SSLClient
#include <WiFiClient.h>
#include "web.h"
#include "bmsble.h"
ESP_SSLClient ssl_client;
WiFiClient basic_client;

static uint32_t lastSync = 0;

bool wifiClientBusy = false;

// Поки триває BLE-сесія з BMS, не запускаємо блокуючий TLS: довгий TLS на
// спільному радіо 2.4 ГГц «морить» відкритий GATT-лінк (co-existence), BMS
// відвалюється і потім довго не підключається. Читання BMS = кілька секунд раз
// на 5 хв, тож cloud sync просто чекає наступного проходу циклу. Якщо ж BMS
// завис у не-IDLE стані надовго — відпускаємо cloud sync. Див. BUG-8.
static bool bmsHoldsRadio()
{
  static uint32_t busySince = 0;

  if (GetBMSstate() == BMS_IDLE)
  {
    busySince = 0;
    return false;
  }

  if (busySince == 0)
    busySince = millis();

  return (millis() - busySince) < 45000;
}

// Клас-пустушка для підрахунку байтів без збереження самих даних
class CountClient : public Print {
  public:
    size_t count = 0;
    virtual size_t write(uint8_t b) {
      count++;
      return 1;
    }
    virtual size_t write(const uint8_t *buffer, size_t size) {
      count += size;
      return size;
    }
};

bool saveSettingsFromJson(JsonVariant payload)
{
  StaticJsonDocument<512> doc;

  JsonArray settings =
    doc.createNestedArray("settings");

  JsonObject item;

  // =================================================
  // id=1 night_start
  // =================================================

  item = settings.createNestedObject();

  item["id"] = 1;
  item["name"] = "Початок нічного режиму";
  item["type"] = "number";
  item["value"] = payload["night_start"] | 23;

  // =================================================
  // id=2 night_end
  // =================================================

  item = settings.createNestedObject();

  item["id"] = 2;
  item["name"] = "Початок денного режиму";
  item["type"] = "number";
  item["value"] = payload["night_end"] | 8;

  // =================================================
  // id=3 lat
  // =================================================

  item = settings.createNestedObject();

  item["id"] = 3;
  item["name"] = "Широта";
  item["type"] = "number";
  item["value"] = payload["lat"] | 0.0;

  // =================================================
  // id=4 lon
  // =================================================

  item = settings.createNestedObject();

  item["id"] = 4;
  item["name"] = "Довгота";
  item["type"] = "number";
  item["value"] = payload["lon"] | 0.0;

  // =================================================
  // CHECK JSON
  // =================================================

  if (doc.overflowed())
  {
    debugLog(
      LOG_GOOGLE,
      "[GoogleCmd] Settings JSON overflow");

    return false;
  }

  // =================================================
  // WRITE TEMP FILE
  // =================================================

  const char *tmpFile = "/settings.tmp";
  const char *settingsFile = "/settings.json";

  LittleFS.remove(tmpFile);

  File f = LittleFS.open(
    tmpFile,
    FILE_WRITE);

  if (!f)
  {
    debugLog(
      LOG_GOOGLE,
      "[GoogleCmd] Can't open settings.tmp");

    return false;
  }

  size_t written =
    serializeJson(doc, f);

  f.close();

  if (written == 0)
  {
    LittleFS.remove(tmpFile);

    debugLog(
      LOG_GOOGLE,
      "[GoogleCmd] Settings write error");

    return false;
  }

  // =================================================
  // REPLACE OLD FILE
  // =================================================

  if (!sdReplaceFile(tmpFile, settingsFile))
  {
    LittleFS.remove(tmpFile);

    debugLog(
      LOG_GOOGLE,
      "[GoogleCmd] Can't rename settings.tmp");

    return false;
  }

  // =================================================
  // RELOAD SETTINGS
  // =================================================

  loadSettings();

  debugLog(
    LOG_GOOGLE,
    "[GoogleCmd] Settings saved");

  return true;
}
// =====================================================
// Прогноз Open-Meteo через контролер
// =====================================================
// З Google Apps Script Open-Meteo часто відповідає 429 (спільний добовий ліміт
// на IP Google), а з домашньої IP ліміт наш власний. Хмара шле fetch_forecast зі
// списком http-URL (рахує й будує їх сама — контролер про масиви не знає);
// контролер бере відповіді звичайним HTTP (без TLS — дані публічні, а TLS на
// ESP32 коштує ~40 КБ суцільної пам'яті), пише у флеш і віддає в наступному
// знімку полем "forecast". Розрахунки — у хмарі (energyManager.js)

#define FORECAST_REQ_FILE      "/forecast_req.json"
#define FORECAST_FILE          "/forecast.json"
#define FORECAST_TMP_FILE      "/forecast.tmp"
#define FORECAST_PART_FILE     "/forecast_part.tmp"
#define FORECAST_HOST_PREFIX   "http://api.open-meteo.com/"   // лише сюди — не проксі в мережу
#define FORECAST_MAX_URLS      4
#define FORECAST_MAX_PART      4096    // байт однієї відповіді (реально ~1,8 КБ)
#define FORECAST_HTTP_TIMEOUT  5000    // мс
#define FORECAST_RETRY_MS      300000  // невдала спроба — повтор через 5 хв
#define FORECAST_MIN_HEAP      20000   // найбільший вільний блок для HTTP

// Адреса Apps Script: /macros/s/<ID розгортання>/exec[?ck=<ключ контролера>].
// Ключ — з майстра «Налаштувати» шаблонної таблиці (apps-script/domovyk); без нього
// хмара приймає дані, лише поки ключ там не задано.
static void googleExecPath(char* out, size_t size)
{
  if (securityCfg.GoogleKey.length())
    snprintf(out, size, "/macros/s/%s/exec?ck=%s",
             securityCfg.GoogleToken.c_str(), securityCfg.GoogleKey.c_str());
  else
    snprintf(out, size, "/macros/s/%s/exec", securityCfg.GoogleToken.c_str());
}

static bool forecastInPayload = false;   // поточний знімок несе /forecast.json

// Сходинки фрагментації (24.11): після прогнозу / TLS найбільший блок падав і вже не
// відновлювався. Пишемо в CORE, якщо після кроку блок менший більш ніж на 2 КБ.
static void logBlockDrop(const char* what, size_t before)
{
  size_t after = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (after + 2048 < before)
    debugLog(LOG_CORE, "[HEAP] %s: найбільший блок %u → %u (free=%u)",
             what, (unsigned)before, (unsigned)after, (unsigned)ESP.getFreeHeap());
}

static bool forecastUrlAllowed(const char* url)
{
  return url && strncmp(url, FORECAST_HOST_PREFIX, strlen(FORECAST_HOST_PREFIX)) == 0;
}

// Команда fetch_forecast: лише записати запит — HTTP окремим кроком циклу,
// бо команди розбираються під файловим замком (див. BUG-33)
static bool saveForecastRequest(JsonVariant payload)
{
  JsonArray urls = payload["urls"];

  if (urls.isNull() || urls.size() == 0 || urls.size() > FORECAST_MAX_URLS)
    return false;

  for (const char* url : urls)
    if (!forecastUrlAllowed(url)) return false;

  File f = LittleFS.open("/forecast_req.tmp", FILE_WRITE);
  if (!f) return false;

  serializeJson(payload, f);
  f.close();

  return sdReplaceFile("/forecast_req.tmp", FORECAST_REQ_FILE);
}

// Одна відповідь Open-Meteo → FORECAST_PART_FILE. true — HTTP 200, розмір у межах
// і це коректний JSON (перевірка потоком, без розбору в пам'ять)
static bool fetchForecastPart(const char* url)
{
  File part = LittleFS.open(FORECAST_PART_FILE, FILE_WRITE);
  if (!part) return false;

  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(FORECAST_HTTP_TIMEOUT);
  http.setTimeout(FORECAST_HTTP_TIMEOUT);

  bool ok = false;

  if (http.begin(client, url))
  {
    int code = http.GET();
    int len = http.getSize();

    if (code == 200 && len <= FORECAST_MAX_PART)
    {
      int written = http.writeToStream(&part);
      ok = written > 0;
      if (!ok) debugLog(LOG_GOOGLE, "[Forecast] writeToStream %d (len %d)", written, len);
    }
    else
    {
      debugLog(LOG_GOOGLE, "[Forecast] HTTP %d, %d байт", code, len);
    }

    http.end();
  }
  else
  {
    debugLog(LOG_GOOGLE, "[Forecast] http.begin не вдався");
  }

  part.flush();
  size_t size = part.size();
  part.close();

  if (!ok || size == 0 || size > FORECAST_MAX_PART)
  {
    if (ok) debugLog(LOG_GOOGLE, "[Forecast] розмір відповіді %u", (unsigned)size);
    return false;
  }

  // Порожній фільтр: ArduinoJson перевіряє синтаксис, нічого не зберігаючи
  StaticJsonDocument<16> filter;
  filter.to<JsonObject>();
  StaticJsonDocument<64> doc;

  File check = LittleFS.open(FORECAST_PART_FILE, FILE_READ);
  if (!check) return false;

  DeserializationError err =
    deserializeJson(doc, check, DeserializationOption::Filter(filter));
  check.close();

  if (err)
    debugLog(LOG_GOOGLE, "[Forecast] JSON %s (%u байт)", err.c_str(), (unsigned)size);

  return !err;
}

static void appendFile(File& out, const char* path)
{
  File in = LittleFS.open(path, FILE_READ);
  if (!in) return;

  uint8_t buf[256];
  int n;
  while ((n = in.read(buf, sizeof(buf))) > 0)
    out.write(buf, n);

  in.close();
}

void processForecastFetch()
{
  static uint32_t lastTry = 0;
  static bool tried = false;

  if (tried && millis() - lastTry < FORECAST_RETRY_MS) return;
  if (wifiClientBusy || WiFi.status() != WL_CONNECTED) return;
  if (!LittleFS.exists(FORECAST_REQ_FILE)) return;
  if (LittleFS.exists(FORECAST_FILE)) return;   // попередній ще не відправлено

  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < FORECAST_MIN_HEAP)
  {
    debugLog(LOG_GOOGLE, "[Forecast] Skip low memory");
    return;
  }

  StaticJsonDocument<2048> req;
  {
    File f = LittleFS.open(FORECAST_REQ_FILE, FILE_READ);
    if (!f) return;
    DeserializationError err = deserializeJson(req, f);
    f.close();

    if (err) { LittleFS.remove(FORECAST_REQ_FILE); return; }
  }

  File out = LittleFS.open(FORECAST_TMP_FILE, FILE_WRITE);
  if (!out) return;

  wifiClientBusy = true;
  size_t blockBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

  out.print("{\"sig\":\"");
  out.print((const char*)(req["sig"] | ""));
  out.print("\",\"results\":[");

  uint8_t n = 0, okCount = 0;

  for (const char* url : req["urls"].as<JsonArray>())
  {
    if (n++) out.print(",");

    if (forecastUrlAllowed(url) && fetchForecastPart(url))
    {
      appendFile(out, FORECAST_PART_FILE);
      okCount++;
    }
    else
    {
      out.print("null");
    }
  }

  out.print("]}");
  out.close();
  LittleFS.remove(FORECAST_PART_FILE);

  logBlockDrop("прогноз", blockBefore);
  wifiClientBusy = false;
  tried = true;
  lastTry = millis();

  debugLog(LOG_GOOGLE, "[Forecast] Open-Meteo: %u з %u", okCount, n);

  if (okCount == 0)
  {
    LittleFS.remove(FORECAST_TMP_FILE);   // запит лишається — повтор через FORECAST_RETRY_MS
    return;
  }

  if (sdReplaceFile(FORECAST_TMP_FILE, FORECAST_FILE))
    LittleFS.remove(FORECAST_REQ_FILE);
}

void processGoogleCommands()
{
  static uint32_t lastGoogleCmdCheck = 0;

  if (millis() - lastGoogleCmdCheck < 10000)  return;
  lastGoogleCmdCheck = millis();

  if (!LittleFS.exists("/google_commands.json"))   return;

  // Попередній ACK ще не відправлено
  if (LittleFS.exists("/google_ack.json"))
  {
    debugLog(LOG_GOOGLE, "[GoogleCmd] Waiting previous ACK" );
    return;
  }

  StaticJsonDocument<2048> ackDoc;

  ackDoc["type"] = "ack";

  JsonArray results = ackDoc.createNestedArray("results");

  parseJsonArrayFromFile("/google_commands.json", "commands", [&](const String & objText)
  {
    StaticJsonDocument<2048> doc;

    if (deserializeJson(doc, objText))
    {
      debugLog( LOG_GOOGLE,"[GoogleCmd] JSON parse error" );
      return;
    }

    JsonObject cmd = doc.as<JsonObject>();

    String id = cmd["id"] | "";
    const char* type = cmd["type"] | "";

    bool success = false;

    //--------------------------------------------------
    // set_control
    //--------------------------------------------------

    if (!strcmp(type, "set_control"))
    {
      uint32_t key = cmd["payload"]["key"];

      int state = cmd["payload"]["value"]["state"];

      success = setControlValue( key, state, true );   // ручна команда з хмари — надсилати завжди
    }

    //--------------------------------------------------
    // save_scheduler
    //--------------------------------------------------

    else if (!strcmp(type, "save_scheduler"))
    {
      success = saveSchedulerJson( cmd["payload"]);
    }

    //--------------------------------------------------
    // save_settings
    //--------------------------------------------------

    else if (!strcmp(type, "save_settings"))
    {
      success = saveSettingsFromJson(cmd["payload"]);
    }

    //--------------------------------------------------
    // fetch_forecast — Open-Meteo по HTTP (processForecastFetch)
    //--------------------------------------------------

    else if (!strcmp(type, "fetch_forecast"))
    {
      success = saveForecastRequest(cmd["payload"]);
    }

    //--------------------------------------------------
    // Unknown command
    //--------------------------------------------------

    else
    {
      debugLog(LOG_GOOGLE,"[GoogleCmd] Unknown command: %s", type );
    }

    //--------------------------------------------------
    // Формуємо ACK
    //--------------------------------------------------

    if (id.length() > 0)
    {
      JsonObject item = results.createNestedObject();

      item["id"] = id;
      item["status"] = success ? "ok" : "error";

      debugLog(LOG_GOOGLE, "[GoogleCmd] %s -> %s", id.c_str(), success ? "OK" : "ERROR");
    }
  });

  if (results.size() == 0)
  {
    debugLog(LOG_GOOGLE,"[GoogleCmd] Nothing processed" );
    return;
  }

  File f = LittleFS.open( "/google_ack.json", FILE_WRITE);

  if (!f)
  {
    debugLog( LOG_GOOGLE,"[GoogleCmd] Can't create ACK file" );
    return;
  }

  serializeJson(ackDoc,f);

  f.close();

  debugLog(LOG_GOOGLE,"[GoogleCmd] ACK saved (%u commands)",results.size());

  LittleFS.remove("/google_commands.json");

  debugLog(LOG_GOOGLE, "[GoogleCmd] Commands file removed");
}




void writeAckPayload(Print& out, void*)
{
    File f = LittleFS.open("/google_ack.json", FILE_READ);

    if (!f)
        return;

    uint8_t buffer[256];

    while (f.available())
    {
        size_t n = f.read(buffer, sizeof(buffer));
        out.write(buffer, n);
    }

    f.close();
}

size_t getAckPayloadLength()
{
    File f = LittleFS.open("/google_ack.json", FILE_READ);

    if (!f)
        return 0;

    CountClient counter;

    uint8_t buffer[256];

    while (f.available())
    {
        size_t n = f.read(buffer, sizeof(buffer));
        counter.write(buffer, n);
    }

    f.close();

    return counter.count;
}
void sendGoogleCommandAck()
{
    static uint32_t lastAckTry = 0;
    if (millis() - lastAckTry < 10000) return;
    lastAckTry = millis();
    if (!LittleFS.exists("/google_ack.json")) return;
    if (WiFi.status() != WL_CONNECTED) return;
    if (securityCfg.GoogleToken.isEmpty()) return;
    if (bmsHoldsRadio()) return;   // не морити відкритий BLE-лінк до BMS
    uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

    if (largest < HEAP_SSL_BLOCK)
    {
        debugLog(LOG_GOOGLE,"[GoogleAck] Skip low memory");
        return;
    }

    size_t payloadLength = getAckPayloadLength();

    if (payloadLength == 0)
    {
        debugLog(LOG_GOOGLE,"[GoogleAck] Empty ACK file");
        return;
    }

    char path[192];
    googleExecPath(path, sizeof(path));

    wifiClientBusy = true;

    bool ok = executeGoogleRequest("script.google.com",
            path,
            payloadLength,
            writeAckPayload,
            nullptr
        );

    ssl_client.stop();

    wifiClientBusy = false;

    if (ok)
    {
        LittleFS.remove("/google_ack.json");

        debugLog(LOG_GOOGLE,"[GoogleAck] ACK sent");
    }
    else
    {
        debugLog(LOG_GOOGLE,"[GoogleAck] Send failed");
    }
}
void sendPostToGoogle()
{
  if (millis() - lastSync < CLOUD_SYNC_INTERVAL) return;
  if (WiFi.status() != WL_CONNECTED)  return;
  if (securityCfg.GoogleToken.isEmpty()) return;
  if (bmsHoldsRadio()) return;   // не морити відкритий BLE-лінк до BMS

  wifiClientBusy = true;

  uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  debugLog(LOG_GOOGLE, "[MEM] free=%u largest=%u", ESP.getFreeHeap(), largest);

  if (largest < HEAP_SSL_BLOCK)
  {
    debugLog(LOG_GOOGLE, "[Cloud] Skip low memory");
    wifiClientBusy = false;
    // наступна спроба — за 10 с, а не на кожному проході циклу (01.12: 13 спроб за секунду, кожна — запис у лог)
    lastSync = millis() - CLOUD_SYNC_INTERVAL + CLOUD_LOWMEM_RETRY_MS;
    return;
  }

  forecastInPayload = false;

  CountClient counter;
  writeCloudPayload(counter);
  size_t payloadLength = counter.count;

  char path[192];
  googleExecPath(path, sizeof(path));
  debugLog(LOG_GOOGLE, "[Cloud] POST size=%u", payloadLength);

  bool requestOk = executeGoogleRequest("script.google.com", path, payloadLength, writeCloudPayloadCLB, nullptr);
  if (!requestOk)
  {
    debugLog(LOG_GOOGLE, "[Cloud] Request failed");
    goto cloud_finish;
  }

  // =====================================================
  // BODY -> файл
  // =====================================================

  if (!saveChunkedResponseToFile(ssl_client, "/google_commands.json"))
  {
    debugLog(LOG_GOOGLE, "[Cloud] Save commands failed");

    // LittleFS.remove("/google_commands.json");
    goto cloud_finish;
  }

  debugLog(LOG_GOOGLE, "[Cloud] Commands downloaded");

  // хмара прийняла знімок разом із прогнозом
  if (forecastInPayload)
    LittleFS.remove(FORECAST_FILE);

cloud_finish:

  heapProbe("cloud: перед stop");
  ssl_client.stop();
  heapProbe("cloud: після stop");
  logBlockDrop("хмара", largest);

  wifiClientBusy = false;

  lastSync = millis();
}

bool saveChunkedResponseToFile(
    Client& client,
    const char* filename)
{
    File file;

    bool fileOpened = false;
    bool firstChunk = true;

    size_t totalBytes = 0;

    uint32_t opStart = millis();

    while (true)
    {
        // захист від зависання: з'єднання закрилось до фінального chunk
        if (!client.connected() && !client.available())
        {
            debugLog(LOG_GOOGLE, "[Cloud] Connection closed before terminator");
            if (fileOpened) { file.close(); LittleFS.remove(filename); }
            return false;
        }

        // загальний таймаут операції
        if (millis() - opStart > 20000)
        {
            debugLog(LOG_GOOGLE, "[Cloud] Chunked read timeout");
            if (fileOpened) { file.close(); LittleFS.remove(filename); }
            return false;
        }

        // ===== читаємо розмір chunk =====

        char chunkLine[16];
        size_t pos = 0;
        uint32_t lineStart = millis();

        while (client.connected() || client.available())
        {
            if (!client.available())
            {
                if (millis() - lineStart > 5000)
                    break;
                delay(1);
                continue;
            }

            char c = client.read();

            if (c == '\n')
                break;

            if (c == '\r')
                continue;

            if (pos < sizeof(chunkLine) - 1)
                chunkLine[pos++] = c;
        }

        chunkLine[pos] = 0;

        if (pos == 0)
        {
            delay(1);  // не даємо циклу голодувати WDT
            continue;
        }

        uint32_t chunkSize =
            strtoul(chunkLine, nullptr, 16);

        // ===== останній chunk =====

        if (chunkSize == 0)
            break;

        uint32_t remaining = chunkSize;

        uint8_t buffer[256];

        while (remaining > 0)
        {
            size_t toRead =
                min(remaining,
                    (uint32_t)sizeof(buffer));

            int bytesRead =
                client.readBytes(
                    buffer,
                    toRead);

            if (bytesRead <= 0)
            {
                debugLog(
                    LOG_GOOGLE,
                    "[Cloud] Chunk read error");

                if (fileOpened)
                {
                    file.close();
                    LittleFS.remove(filename);
                }

                return false;
            }

            // ===== Аналізуємо перший chunk =====

            if (firstChunk)
            {
                firstChunk = false;
                heapProbe("cloud: перша порція");

                String head;
                head.reserve(bytesRead);

                for (int i = 0; i < bytesRead; i++)
                    head += (char)buffer[i];

                // ===== черга порожня =====

                if (head.indexOf("\"commands\":[]") >= 0)
                {
                    debugLog(
                        LOG_GOOGLE,
                        "[Cloud] No pending commands");

                    // дочитуємо відповідь до кінця,
                    // але файл не створюємо.
                    // Прочитане вже — не дочитуємо вдруге: раніше тут чекали ще
                    // bytesRead байт, яких немає, і readBytes висів до тайм-ауту
                    // TLS (15 с) — з відкритим з'єднанням і зупиненим циклом.
                    // Саме тут пам'ять падала до 1,6 КБ (заміри 1.1.76).
                    remaining -= bytesRead;

                    while (remaining > 0)
                    {
                        size_t skip =
                            min(
                                remaining,
                                (uint32_t)sizeof(buffer));

                        client.readBytes(
                            buffer,
                            skip);

                        remaining -= skip;
                    }

                    heapProbe("cloud: відповідь без команд");
                    return true;
                }

                // ===== відкриваємо файл тільки якщо є команди =====

                file =
                    LittleFS.open(
                        filename,
                        FILE_WRITE);

                if (!file)
                {
                    debugLog(
                        LOG_GOOGLE,
                        "[Cloud] Can't open %s",
                        filename);

                    return false;
                }

                fileOpened = true;
            }

            // ===== записуємо =====

            if (fileOpened)
            {
                if (file.write(buffer, bytesRead)
                    != (size_t)bytesRead)
                {
                    debugLog(
                        LOG_GOOGLE,
                        "[Cloud] file write error");

                    file.close();

                    LittleFS.remove(filename);

                    return false;
                }
            }

            totalBytes += bytesRead;

            remaining -= bytesRead;
        }

        // ===== пропускаємо CRLF =====

        if (client.available())
            client.read();

        if (client.available())
            client.read();
    }

    heapProbe("cloud: відповідь прочитана");

    if (fileOpened)
    {
        file.close();

        debugLog(
            LOG_GOOGLE,
            "[Cloud] Saved %u bytes to %s",
            totalBytes,
            filename);
    }

    return true;
}
void processCloudSync()
{

  sendPostToGoogle();
}

bool executeGoogleRequest(
  const char* initialHost,
  const char* initialPath,
  size_t contentLength,
  void (*payloadWriter)(
    Print&,
    void*
  ),
  void* context)
{
  char host[128];
  char path[512];
  char redirectUrl[768];

  host[0] = 0;
  path[0] = 0;
  redirectUrl[0] = 0;

  wifiClientBusy = true;

  strlcpy(host, initialHost, sizeof(host));
  strlcpy(path, initialPath, sizeof(path));

  ssl_client.setClient(&basic_client);
  ssl_client.setInsecure();
  ssl_client.setBufferSizes(3072, 1024);

#if defined(ESP32)
  ssl_client.setSessionTimeout(15);
#endif

  // =====================================================
  // STEP 1 : POST -> script.google.com
  // =====================================================

  heapProbe("cloud: перед TLS 1");
  if (!ssl_client.connect(host, 443))
  {
    debugLog(
      LOG_GOOGLE,
      "[Cloud] TLS connect failed"
    );
    wifiClientBusy = false;
    ssl_client.stop();
    return false;
  }

  ssl_client.printf(
    "POST %s HTTP/1.1\r\n",
    path);

  ssl_client.printf(
    "Host: %s\r\n",
    host);

  ssl_client.println(
    "Content-Type: application/json");

  ssl_client.printf(
    "Content-Length: %u\r\n",
    contentLength);

  ssl_client.println(
    "Connection: close\r\n");

  payloadWriter( ssl_client, context);
  heapProbe("cloud: TLS 1 + POST");

  //payloadWriter(ssl_client);

  uint32_t start = millis();

  // Apps Script обробляє знімок кілька секунд (30.11: ~5 с на 23 КБ) — 5 с замало, обмін щохвилини обривався
  while (!ssl_client.available())
  {
    if (!ssl_client.connected())
      break;

    if (millis() - start > GOOGLE_POST_WAIT_MS)
    {
      debugLog(LOG_GOOGLE, "[Cloud] Немає відповіді за %u с", (unsigned)(GOOGLE_POST_WAIT_MS / 1000));
      wifiClientBusy = false;
      ssl_client.stop();
      return false;
    }

    delay(10);
  }

  if (!ssl_client.available())
  {
    debugLog(LOG_GOOGLE, "[Cloud] З'єднання закрито без відповіді (%u мс)", (unsigned)(millis() - start));
    wifiClientBusy = false;
    ssl_client.stop();
    return false;
  }

  debugLog(LOG_GOOGLE, "[Cloud] Відповідь за %u мс", (unsigned)(millis() - start));

  String line =
    ssl_client.readStringUntil('\n');

  line.trim();

  debugLog(
    LOG_GOOGLE,
    "[Cloud] Initial status: %s",
    line.c_str());

  while (ssl_client.available())
  {
    line =
      ssl_client.readStringUntil('\n');

    line.trim();

    if (line.length() == 0)
      break;

    if (
      line.startsWith("Location:") ||
      line.startsWith("location:")
    )
    {
      String tmp =
        line.substring(9);

      tmp.trim();

      strlcpy(
        redirectUrl,
        tmp.c_str(),
        sizeof(redirectUrl));
    }
  }


  ssl_client.stop();

  if (redirectUrl[0] == 0)
  {
    debugLog(
      LOG_GOOGLE,
      "[Cloud] Redirect not found");
    wifiClientBusy = false;
    return false;
  }

  // =====================================================
  // STEP 2 : parse redirect
  // =====================================================

  char* url = redirectUrl;

  if (
    strncmp(
      url,
      "https://",
      8) == 0)
  {
    url += 8;
  }

  char* slash =
    strchr(url, '/');

  if (!slash)
  {
    debugLog(
      LOG_GOOGLE,
      "[Cloud] Bad redirect URL");
    wifiClientBusy = false;
    return false;
  }

  size_t hostLen =
    slash - url;

  if (hostLen >= sizeof(host))
  {
    debugLog(
      LOG_GOOGLE,
      "[Cloud] Host buffer overflow");
    wifiClientBusy = false;
    return false;
  }

  memcpy(
    host,
    url,
    hostLen);

  host[hostLen] = 0;

  strlcpy(
    path,
    slash,
    sizeof(path));

  debugLog(
    LOG_GOOGLE,
    "[Cloud] Redirect host=%s",
    host);

  // =====================================================
  // STEP 3 : GET redirect
  // =====================================================

  heapProbe("cloud: перед TLS 2");
  if (!ssl_client.connect(host, 443))
  {
    debugLog(
      LOG_GOOGLE,
      "[Cloud] Redirect connect failed");
    wifiClientBusy = false;
    return false;
  }

  ssl_client.printf(
    "GET %s HTTP/1.1\r\n",
    path);

  ssl_client.printf(
    "Host: %s\r\n",
    host);

  ssl_client.println(
    "Connection: close\r\n");

  start = millis();

  while (!ssl_client.available())
  {
    if (!ssl_client.connected())
      break;

    if (millis() - start > 5000)
    {
      debugLog(LOG_GOOGLE, "[Cloud] Редирект: немає відповіді за 5 с");
      ssl_client.stop();
      wifiClientBusy = false;
      return false;
    }

    delay(10);
  }

  if (!ssl_client.available())
  {
    debugLog(LOG_GOOGLE, "[Cloud] Редирект: з'єднання закрито без відповіді");
    ssl_client.stop();
    wifiClientBusy = false;
    return false;
  }

  line =
    ssl_client.readStringUntil('\n');

  line.trim();

  debugLog(
    LOG_GOOGLE,
    "[Cloud] Final status: %s",
    line.c_str());

  // =====================================================
  // Skip HTTP headers
  // =====================================================

  while (ssl_client.available())
  {
    line =
      ssl_client.readStringUntil('\n');

    if (
      line == "\r" ||
      line.length() <= 1)
    {
      break;
    }
  }

  // IMPORTANT:
  // ssl_client тепер стоїть на початку body
  wifiClientBusy = false;
  heapProbe("cloud: TLS 2 + відповідь");
  return true;
}

void writeCloudPayloadCLB(
  Print& out,
  void* context)
{
  // context тут не використовується
  writeCloudPayload(out);
}

void writeCloudPayload(Print & out)
{

  out.print("{");

  uint8_t mac[6];
  WiFi.macAddress(mac);


  out.printf(
    "\"controllerId\":\"%02X:%02X:%02X:%02X:%02X:%02X\",",
    mac[0], mac[1], mac[2],
    mac[3], mac[4], mac[5]);

  out.printf(
    "\"fwVersion\":\"%s %s\",",
    FW_VERSION,
    FW_BUILD_DATE);

  // мова за замовчуванням для сторінок хмари (apps-script/domovyk/cloud/i18n.js)
  out.printf("\"lang\":\"%s\",", uiLang);

  char controllerName[64];

  getControllerName(
    controllerName,
    sizeof(controllerName));

  out.printf(
    "\"name\":\"%s\",",
    controllerName);

  out.print("\"status\":");
  writeStatusJson(out);

  out.print(",");

  out.print("\"values\":");
  writeValuesJson(out);

  out.print(",");

  out.print("\"controls\":");
  writeControlsJson(out);

  out.print(",");

  out.print("\"scheduler\":");
  writeSchedulerJson(out);

  // Прогноз Open-Meteo, якщо контролер його взяв (processForecastFetch).
  // Знімок пишеться двічі (довжина, потім відправка) — файл між ними не змінюється
  if (LittleFS.exists(FORECAST_FILE))
  {
    out.print(",\"forecast\":");

    File f = LittleFS.open(FORECAST_FILE, FILE_READ);
    if (f)
    {
      uint8_t buf[256];
      int n;
      while ((n = f.read(buf, sizeof(buf))) > 0)
        out.write(buf, n);
      f.close();
    }
    else
    {
      out.print("null");
    }

    forecastInPayload = true;
  }

  out.print("}");

}

bool getControllerName(char* name, size_t size) {
  // 1. Fixed string literal syntax (added missing quotes)
  File file = LittleFS.open("/controllers.json");
  if (!file) {
    snprintf(name, size, "Unknown");
    return false;
  }

  // 2. Used JsonDocument (ArduinoJson v7 syntax) or StaticJsonDocument
  StaticJsonDocument<1024> doc;
  DeserializationError err = deserializeJson(doc, file);
  file.close();

  if (err) {
    snprintf(name, size, "Unknown");
    return false;
  }

  String currentIp = WiFi.localIP().toString();
  JsonArray controllers = doc["controllers"].as<JsonArray>();

  for (JsonObject ctrl : controllers) {
    const char* ip = ctrl["ip"];
    // 3. String comparison fix
    if (ip && currentIp == ip) {
      const char* ctrlName = ctrl["name"] | "Unknown";
      // 4. Safely copy the string buffer into the output pointer
      snprintf(name, size, "%s", ctrlName);
      return true;
    }
  }

  snprintf(name, size, "Unknown");
  return false;
}
