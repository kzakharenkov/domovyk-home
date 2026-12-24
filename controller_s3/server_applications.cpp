// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <math.h>
#include <memory>
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"
#include "cloudsync.h"
#include "labels.h"
#include "notify.h"

extern AsyncWebServer server;

AppSettingHandlerEntry settingHandlers[] = {

  { "charger", handleChargerSetting }

};


// =====================================================
// MAIN DISPATCHER
// =====================================================

bool handleAppSettings(JsonObject settings)
{
  const char* id = settings["id"];

  if (!id)
    return false;

  bool handled = false;

  parseJsonArrayFromFile(
    "/apps.json",
    "apps",
    [&](const String & objJson)
  {
    if (handled)
      return;

    StaticJsonDocument<1024> doc;

    if (deserializeJson(doc, objJson))
      return;

    JsonObject app = doc.as<JsonObject>();

    const char* appId = app["id"] | "";

    if (strcmp(appId, id) != 0)
      return;

    const char* typeId = app["typeId"] | "";

    for (auto &h : settingHandlers)
    {
      if (strcmp(typeId, h.typeId) == 0)
      {
        handled = h.fn(app, settings);
        return;
      }
    }
  });

  return handled;
}


// =====================================================
// Термостат: задана вдень / вночі з вікна на головній (POST /api/settings/set {id, base, nbase})
// Пише weather.base/nbase/hyst і дзеркальні межі preset (= задана ∓ гістерезис) — їх читає ESP32 на 1.1.x
// і середину меж — S3 без компенсації. 1 — збережено, 0 — немає такого термостата, -1 — файл зайнятий / помилка
// =====================================================

#define THERMO_SET_MIN  5.0f
#define THERMO_SET_MAX  30.0f

static float thermoClampSet(float v)
{
  if (isnan(v)) return NAN;
  return min(max(v, THERMO_SET_MIN), THERMO_SET_MAX);
}

static int saveThermostatSetpoints(JsonObject settings)
{
  const char* id = settings["id"] | "";
  float newBase = settings.containsKey("base") ? thermoClampSet(settings["base"] | NAN) : NAN;
  float newNight = settings.containsKey("nbase") ? thermoClampSet(settings["nbase"] | NAN) : NAN;
  if (isnan(newBase) && isnan(newNight))
    return 0;

  SdLock sdGuard(500);
  if (!sdGuard)
    return -1;

  File out = LittleFS.open("/apps_tmp.json", FILE_WRITE);
  if (!out)
    return -1;

  out.print("{\"apps\":[");
  bool first = true;
  bool found = false;

  bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
  [&](const String & objJson) {

    StaticJsonDocument<2048> doc;
    if (deserializeJson(doc, objJson) || doc.overflowed()) { sdCopyRawObject(out, objJson, first); return; }

    if (strcmp(doc["id"] | "", id) == 0 && strcmp(doc["typeId"] | "", "thermostat") == 0)
    {
      JsonObject preset = doc["preset"].is<JsonObject>() ? doc["preset"].as<JsonObject>()
                                                         : doc.createNestedObject("preset");
      JsonObject weather = doc["weather"].is<JsonObject>() ? doc["weather"].as<JsonObject>()
                                                           : doc.createNestedObject("weather");

      // поточні задана й гістерезис — як їх бере прошивка (див. ensureThermoStatesLoaded)
      float dl = preset["dllimit"] | 0.0f, dh = preset["dhlimit"] | 0.0f;
      float nl = preset["nllimit"] | 0.0f, nh = preset["nhlimit"] | 0.0f;
      bool on = weather["on"] | false;
      float hyst = weather["hyst"] | 0.3f;
      float base = weather["base"] | 20.0f;
      float night = weather["nbase"] | (base - (weather["night"] | 1.5f));
      if (!on)
      {
        if (dh > dl && dl > 0) { base = (dl + dh) / 2; hyst = (dh - dl) / 2; }
        if (nh >= 50) night = THERMO_NO_HEAT_SET;
        else if (nh > nl && nl > 0) night = (nl + nh) / 2;
      }
      hyst = min(max(hyst, 0.1f), 2.0f);

      if (!isnan(newBase))  base = newBase;
      if (!isnan(newNight)) night = newNight;
      base  = roundf(base * 10) / 10;
      night = roundf(night * 10) / 10;
      hyst  = roundf(hyst * 10) / 10;

      weather["base"] = base;
      weather["nbase"] = night;
      weather["hyst"] = hyst;
      weather.remove("night");
      preset["dllimit"] = roundf((base - hyst) * 10) / 10;
      preset["dhlimit"] = roundf((base + hyst) * 10) / 10;
      preset["nllimit"] = roundf((night - hyst) * 10) / 10;
      preset["nhlimit"] = roundf((night + hyst) * 10) / 10;

      if (doc.overflowed()) { sdCopyRawObject(out, objJson, first); return; }
      found = true;
      debugLog(LOG_THERMOSTAT, "[WEB] thermostat %s: base=%.1f nbase=%.1f hyst=%.1f", id, base, night, hyst);
    }

    if (!first) out.print(",");
    serializeJson(doc, out);
    first = false;
  });

  out.print("]}");
  out.close();

  if (!found)
  {
    LittleFS.remove("/apps_tmp.json");
    return 0;
  }

  if (!sdReplaceFile("/apps_tmp.json", "/apps.json", readOk))
    return -1;

  memoryStatusInvalidate();
  thermoStateDirty = true;
  return 1;
}


AppHandler handlers[] = {
  { "time_control_value", handleTimeValueStates },
  { "value_control", handleValueStates },
  { "charger", handleCharger },
  { "thermostat", handlethermoStates },
  { "solar_state", handlesolarStates },
  { "device_control",    handleDeviceControl },
  { "event_detector",    handleDetectorStates }

};




 void writeCommonFields(
    JsonObject app,
    Print& out,
    bool& first)
{
    jsonString(out, first, "id",      app["id"]      | "");
    jsonString(out, first, "label",   app["name"]    | "");
    jsonBool  (out, first, "enabled", app["enabled"] | false);

    jsonString(
        out,
        first,
        "view",
        app["view"] | "card");

    if (app["group"].is<JsonObject>())
    {
        jsonField(out, first, "group");
        serializeJson(app["group"], out);
    }

    // Людські тексти стану з налаштувань тривоги («Двері двору відчинено» / «зачинено»):
    // хмара й чат-помічник кажуть їх замість «увага, значення 1». serializeJson —
    // бо тексти вводить користувач (лапки, емодзі).
    JsonObject alert =
        app["alert"];

    if (!alert.isNull())
    {
        const char* at = alert["alertText"] | "";
        const char* nt = alert["normalText"] | "";

        if (*at)
        {
            jsonField(out, first, "alertText");
            serializeJson(alert["alertText"], out);
        }

        if (*nt)
        {
            jsonField(out, first, "normalText");
            serializeJson(alert["normalText"], out);
        }

        // Клавдії можна озвучити зміну стану (з 1.1.109): у застосунку відмічено «Клавдія», і нічний
        // фільтр сповіщення зараз не забороняє (ті самі правила, що й для звуку контролера)
        if ((alert["klavdia"] | false) && ((alert["night"] | true) || !isNightHours()))
            jsonBool(out, first, "say", true);
    }

    JsonObject controls =
        app["controls"];

    if (!controls.isNull() && controls.size())
    {
        JsonPair kv =
            *controls.begin();

        jsonUInt(
            out,
            first,
            "control",
            kv.value().as<uint32_t>());
    }
}
bool handleAppByType(
  JsonObject app,
  Print& out,
  bool& firstField)
{
  const char* typeId =
    app["typeId"] | "";

  for (auto& h : handlers)
  {
    if (strcmp(typeId, h.typeId) == 0)
    {
      return h.fn(
               app,
               out,
               firstField);
    }
  }

  return false;
}
const char* paramToName(const char* param) {
  if (strcmp(param, "temp") == 0) return "Температура";
  if (strcmp(param, "voltage") == 0) return "Напруга";
  if (strcmp(param, "current") == 0) return "Струм";
  if (strcmp(param, "power") == 0) return "Потужність";
  if (strcmp(param, "pswitch") == 0) return "Реле 220В";
  return param;
}
void setupApplicationApi()
{
  server.on("/api/apps/display", HTTP_GET, handleAppDisplay);
  server.on("/api/values/list", HTTP_GET, handleValuesList);

  // назви параметрів від користувача (2.1.0, labels.h) — для сторінки пристроїв
  server.on("/api/labels", HTTP_GET, [](AsyncWebServerRequest* request) {
    static size_t sizeHint = 512;
    sendJsonStream(request, sizeHint, [](Print& out) { writeLabelsJson(out); });
  });
  server.on("/api/controls/list", HTTP_GET, handleCtrlList);
  server.on("/api/apps/status", HTTP_GET, handleAppStatus);
  server.on("/api/apps/cache", HTTP_GET, handleCacheDump);
  server.on("/api/apps/ctrlcache", HTTP_GET, handleCtrlCacheDump);
  server.on("/api/apps/history", HTTP_GET, handleAppsHistory);

  // Провітрювання кімнати: ?id=<id застосунку>&on=1|0. Застосовує loop() за мить
  server.on("/api/thermostat/airing", HTTP_POST, [](AsyncWebServerRequest* request) {
    if (!request->hasParam("id"))
    {
      sendCors(request, 400, "application/json", "{\"error\":\"missing id\"}");
      return;
    }

    bool on = !request->hasParam("on") || request->getParam("on")->value() != "0";
    requestThermoAiring(request->getParam("id")->value().c_str(), on);

    sendCors(request, 200, "application/json", "{\"ok\":true}");
  });

  // «Мені холодно»: ?id=<id застосунку>&on=1|0 — кімната гріється до +1 °C (до 60 хв). Застосовує loop()
  server.on("/api/thermostat/warm", HTTP_POST, [](AsyncWebServerRequest* request) {
    if (!request->hasParam("id"))
    {
      sendCors(request, 400, "application/json", "{\"error\":\"missing id\"}");
      return;
    }

    bool on = !request->hasParam("on") || request->getParam("on")->value() != "0";
    requestThermoWarm(request->getParam("id")->value().c_str(), on);

    sendCors(request, 200, "application/json", "{\"ok\":true}");
  });

  // =====================================================
  // /api/settings/set
  // =====================================================

  server.on(
    "/api/settings/set",
    HTTP_POST,

    [](AsyncWebServerRequest * request)
  {
  },

  NULL,

  [](AsyncWebServerRequest * request,
     uint8_t *data,
     size_t len,
     size_t index,
     size_t total)
  {
    StaticJsonDocument<512> doc;

    DeserializationError err =
      deserializeJson(doc, data, len);

    if (err)
    {
      sendCors(request, 
        400,
        "text/plain",
        "BAD_JSON"
      );
      return;
    }

    JsonObject settings =
      doc.as<JsonObject>();

    if (!settings.containsKey("id"))
    {
      sendCors(request, 
        400,
        "text/plain",
        "NO_ID"
      );
      return;
    }

    // термостат: задана вдень / вночі (вікно на головній)
    if (settings.containsKey("base") || settings.containsKey("nbase"))
    {
      int r = saveThermostatSetpoints(settings);
      if (r < 0)
        sendCors(request, 503, "text/plain", "BUSY");
      else if (r == 0)
        sendCors(request, 404, "text/plain", "NOT_FOUND");
      else
        sendCors(request, 200, "text/plain", "OK");
      return;
    }

    if (!handleAppSettings(settings))
    {
      sendCors(request, 
        404,
        "text/plain",
        "NOT_FOUND"
      );
      return;
    }

    sendCors(request, 
      200,
      "text/plain",
      "OK"
    );
  });

  server.on("/api/apps/catalog", HTTP_GET, [](AsyncWebServerRequest * request)
  {
    ApiTimer timer("apps/catalog");

    // Файлом через чергу (web_static.cpp), а не збиранням у AsyncResponseStream: той буфер росте на кожному
    // print і при фрагментованому heap мовчки обривався — сторінка застосунків отримувала битий каталог
    // і з першого разу показувалась без застосунків (2026-12-06)
    if (!sendSdFile(request, "/apps_catalog.json", "application/json", true))
      request->send(404, "application/json", "{\"error\":\"no catalog\"}");
  });

  server.on("/api/apps/list", HTTP_GET, [](AsyncWebServerRequest * request)
  {
    ApiTimer timer("apps/list");

    if (!sendSdFile(request, "/apps.json", "application/json"))   // черга — web_static.cpp
      request->send(200, "application/json", "{\"apps\":[]}");
  });

  server.on(
    "/api/apps/delete",
    HTTP_POST,
  [](AsyncWebServerRequest * request) {},
  NULL,
  [](AsyncWebServerRequest * request, uint8_t* data, size_t len, size_t, size_t)
  {
    ApiTimer timer("apps/delete");
    StaticJsonDocument<128> body;

    if (deserializeJson(body, data, len)) {
      request->send(400, "application/json", "{\"error\":\"bad json\"}");
      return;
    }

    const char* id = body["id"];
    if (!id) {
      request->send(400, "application/json", "{\"error\":\"id required\"}");
      return;
    }

    debugLog(LOG_CORE, "[WEB] apps/delete id=%s", id);

    // Обробник працює в задачі async_tcp: довге очікування файлового замка разом із переписуванням
    // apps.json перевищувало 5 с сторожового таймера (рестарт). Не дочекалися — 503,
    // сторінка повторить запит.
    SdLock sdGuard(500);
    if (!sdGuard) {
      request->send(503, "application/json", "{\"error\":\"sd busy\"}");
      return;
    }

    File out = LittleFS.open("/apps_tmp.json", FILE_WRITE);
    if (!out) {
      request->send(500, "application/json", "{\"error\":\"write fail\"}");
      return;
    }

    out.print("{\"apps\":[");
    bool first = true;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
    [&](const String & objJson) {

      StaticJsonDocument<2048> doc;
      if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

      if (strcmp(doc["id"] | "", id) == 0) {
        // ❌ пропускаємо (видаляємо)
        return;
      }

      if (!first) out.print(",");
      serializeJson(doc, out);
      first = false;
    });

    out.print("]}");
    out.close();

    if (!sdReplaceFile("/apps_tmp.json", "/apps.json", readOk)) {
      request->send(500, "application/json", "{\"error\":\"save fail\"}");
      return;
    }
    memoryStatusInvalidate();

    request->send(200, "application/json", "{\"status\":\"deleted\"}");
    notifyAppsChanged();
  });
  server.on(
    "/api/apps/add",
    HTTP_POST,
  [](AsyncWebServerRequest * request) {},
  NULL,
  [](AsyncWebServerRequest * request, uint8_t* data, size_t len, size_t, size_t)
  {
    ApiTimer timer("apps/add");
    StaticJsonDocument<2048> body;

    if (deserializeJson(body, data, len)) {
      request->send(400, "application/json", "{\"error\":\"bad json\"}");
      return;
    }

    const char* id = body["id"];
    if (!id) {
      request->send(400, "application/json", "{\"error\":\"id required\"}");
      return;
    }

    debugLog(LOG_CORE, "[WEB] apps/add id=%s", id);

    // див. apps/delete: коротке очікування файлового замка, інакше 503 і повтор зі сторінки
    SdLock sdGuard(500);
    if (!sdGuard) {
      request->send(503, "application/json", "{\"error\":\"sd busy\"}");
      return;
    }

    File out = LittleFS.open("/apps_tmp.json", FILE_WRITE);
    if (!out) {
      request->send(500, "application/json", "{\"error\":\"write fail\"}");
      return;
    }

    out.print("{\"apps\":[");
    bool first = true;
    bool updated = false;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
    [&](const String & objJson) {

      StaticJsonDocument<2048> doc;
      if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

      // 🔁 якщо той самий id → замінюємо
      if (strcmp(doc["id"] | "", id) == 0) {

        if (!first) out.print(",");
        serializeJson(body, out);
        first = false;

        updated = true;
        return;
      }

      if (!first) out.print(",");
      serializeJson(doc, out);
      first = false;
    });

    // ➕ якщо не було — додаємо
    if (!updated) {
      if (!first) out.print(",");
      serializeJson(body, out);
    }

    out.print("]}");
    out.close();

    if (!sdReplaceFile("/apps_tmp.json", "/apps.json", readOk)) {
      request->send(500, "application/json", "{\"error\":\"save fail\"}");
      return;
    }
    memoryStatusInvalidate();

    request->send(200, "application/json", "{\"status\":\"ok\"}");
    chargerStatesDirty = true;
    TimeValueStateDirty = true;
    ValueStateDirty = true;
    thermoStateDirty = true;
    solarStateDirty = true;
    detectorStateDirty = true;
    notifyAppsChanged();   // «Керування пристроєм» у сповіщеннях — перечитати, за чим стежити
  });

  server.on("/api/controls/set", HTTP_POST,
  [](AsyncWebServerRequest * request) {},
  NULL,
  [](AsyncWebServerRequest * request, uint8_t *data, size_t len,
     size_t index, size_t total)
  {
    StaticJsonDocument<512> doc;

    DeserializationError err =
      deserializeJson(doc, data, len);

    if (err)
    {
      sendCors(request, 400, "application/json",
                    "{\"error\":\"bad_json\"}");
      return;
    }

    uint32_t key = doc["key"].as<uint32_t>() | 0;
    int value = doc["value"] | 0;

    if (key == 0)
    {
      sendCors(request, 400, "application/json",
                    "{\"error\":\"bad_key\"}");
      return;
    }

    bool ok = setControlValue(key, value, true);   // ручна команда — надсилати завжди

    if (!ok)
    {
      sendCors(request, 500, "application/json",
                    "{\"error\":\"set_failed\"}");
      return;
    }

    sendCors(request, 200, "application/json",
                  "{\"success\":true}");
  });

}

void handleAppDisplay(AsyncWebServerRequest *request)
{
  File f = LittleFS.open("/apps.json");
  if (!f) {
    request->send(500, "application/json", "{\"error\":\"no apps\"}");
    return;
  }

  AsyncResponseStream *response =
    request->beginResponseStream("application/json");

  response->print("{\"apps\":[");

  bool first = true;

  parseJsonArrayFromFile("/apps.json", "apps",
  [&](const String & objJson) {

    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, objJson)) return;

    // тільки display apps
    if ((doc["type"] | 0) != 1) return;

    const char* id = doc["id"];
    const char* name = doc["name"];
    const char* icon = doc["icon"] | "";
    const char* unit = doc["unit"] | "";
    const char* tooltip = doc["tooltip"] | "";

    JsonObject inputs = doc["inputs"];
    if (!inputs) return;

    // 🔥 беремо перший input (для display достатньо 1)
    uint32_t key = 0;

    for (JsonPair kv : inputs) {
      key = kv.value().as<uint32_t>();
      break;
    }

    float value;
    bool ok = getValue(key, value);

    if (!first) response->print(",");
    first = false;

    response->print("{");

    response->printf("\"id\":\"%s\",", id);
    response->printf("\"name\":\"%s\",", name);
    response->printf("\"icon\":\"%s\",", icon);
    response->printf("\"unit\":\"%s\",", unit);
    response->printf("\"tooltip\":\"%s\",", tooltip);

    if (ok) {
      response->printf("\"value\":%.2f,", value);
      response->print("\"valid\":true");
    } else {
      response->print("\"value\":null,");
      response->print("\"valid\":false");
    }

    response->print("}");
  });

  response->print("]}");
  request->send(response);
}

void handleValuesList(
  AsyncWebServerRequest* request)
{
  static size_t sizeHint = 2048;

  ApiTimer timer("values/list");

  sendJsonStream(request, sizeHint, [](Print& out) { writeValuesJson(out); });
}

void writeValuesJson(Print& out)
{
  out.print("{\"values\":[");

  bool firstItem = true;

  parseJsonArrayFromFile(
    "/devices.json",
    "devices",
    [&](const String & objJson)
  {
    // лише потрібні поля: запис вузла з ключем, прошивкою й батареєю великий
    StaticJsonDocument<96> filter;
    filter["id"] = true;
    filter["name"] = true;
    filter["params"] = true;

    StaticJsonDocument<1024> doc;

    if (deserializeJson(doc, objJson, DeserializationOption::Filter(filter)))
      return;

    const char* devId =
      doc["id"] | "";

    const char* devName =
      doc["name"] | devId;

    JsonObject params =
      doc["params"];

    if (!params)
      return;

    for (JsonPair kv : params)
    {
      const char* param =
        kv.key().c_str();

      uint32_t key =
        kv.value().as<uint32_t>();

      uint8_t restType = 0;
      char restLabel[REST_LABEL_LEN];
      bool isRest =
        restParamInfo(key, restLabel, sizeof(restLabel), restType);

      // для REST тип задає користувач; для решти — як і раніше, з ключа
      uint32_t paramType =
        isRest ? restType : getParam(key);

      float value;

      bool valid =
        getValue(key, value);

      if (!firstItem)
        out.print(",");

      firstItem = false;

      out.print("{");

      bool firstField = true;

      jsonUInt(out, firstField, "key", key);
      jsonString(out, firstField, "deviceId", devId);
      jsonString(out, firstField, "deviceName", devName);
      jsonString(out, firstField, "param", param);
      jsonUInt(out, firstField, "paramType", paramType);

      // ключ ключниці: key3 → «Ключ 3»; назва від користувача — через « · » (labels.h)
      char base[REST_LABEL_LEN];
      int keyNo = 0;
      if (sscanf(param, "key%d", &keyNo) == 1 && keyNo > 0 && keyNo <= 8)
        snprintf(base, sizeof(base), "Ключ %d", keyNo);
      else
        strlcpy(base, isRest ? restLabel : paramToName(param), sizeof(base));

      char own[LABEL_NAME_LEN];
      bool haveOwn = labelGet(key, own, sizeof(own));

      char label[160];
      snprintf(
        label,
        sizeof(label),
        haveOwn ? "%s / %s · %s" : "%s / %s",
        devName,
        base,
        own);

      jsonString(out, firstField, "label", label);

      if (valid)
      {
        jsonFloat(out, firstField, "value", value);
        jsonBool(out, firstField, "valid", true);
      }
      else
      {
        jsonBool(out, firstField, "valid", false);
      }

      out.print("}");
    }
  });

  out.print("]}");
}


void handleCtrlList(
  AsyncWebServerRequest* request)
{
  static size_t sizeHint = 2048;

  ApiTimer timer("controls/list");

  sendJsonStream(request, sizeHint, [](Print& out) { writeControlsJson(out); });
}
void writeControlsJson(Print& out)
{
  out.print("{\"controls\":[");

  bool first = true;

  parseJsonArrayFromFile(
    "/devices.json",
    "devices",
    [&](const String & objJson)
  {
    StaticJsonDocument<1024> doc;

    if (deserializeJson(doc, objJson))
      return;

    const char* devId =
      doc["id"] | "";

    const char* devName =
      doc["name"] | devId;

    JsonObject ctrl =
      doc["controls"];

    if (!ctrl)
      return;

    for (JsonPair kv : ctrl)
    {
      const char* param =
        kv.key().c_str();

      uint32_t key =
        kv.value().as<uint32_t>();

      if (!first)
        out.print(",");

      first = false;

      out.print("{");

      out.printf(
        "\"key\":%u,",
        key);

      out.printf(
        "\"deviceId\":\"%s\",",
        devId);

      out.printf(
        "\"deviceName\":\"%s\",",
        devName);

      out.printf(
        "\"control\":\"%s\",",
        param);

      out.printf(
        "\"label\":\"%s / %s\"",
        devName,
        paramToName(param));

      out.print("}");
    }
  });

  out.print("]}");
}

bool writeStatusJson(Print& out)
{
    out.print("{");

    //=================================================
    // Local time
    //=================================================

    time_t now = time(nullptr);

    struct tm tm;
    localtime_r(&now, &tm);

    char iso[20];

    strftime(
        iso,
        sizeof(iso),
        "%Y-%m-%d %H:%M:%S",
        &tm);

    out.print("\"localtime\":{");

    out.printf("\"ts\":%u,", (uint32_t)now);
    out.printf("\"hour\":%d,", tm.tm_hour);
    out.printf("\"min\":%d,", tm.tm_min);   // «час доби» в умовах (2.1.0)

    out.printf(
        "\"night\":%s,",
        isNightHours() ? "true" : "false");

    out.printf(
        "\"night_start\":%d,",
        night_start);

    out.printf(
        "\"night_end\":%d,",
        night_end);

    out.printf(
        "\"lat\":%.6f,",
        lat);

    out.printf(
        "\"lon\":%.6f,",
        lng);

    out.printf(
        "\"iso\":\"%s\"",
        iso);

    out.print("},");

    //=================================================
    // Apps
    //=================================================

    out.print("\"status\":[");

    bool firstApp = true;

    // файли зайняті довше 3 с — false: порожній список сторінка сприйняла б як
    // «застосунків немає» і стерла б усі картки
    bool readOk = parseJsonArrayFromFile(
        "/apps.json",
        "apps",
        [&](const String& objJson)
        {
            StaticJsonDocument<1536> app;   // термостат із блоком weather > 1 КБ

            if (deserializeJson(app, objJson))
                return;

            //-------------------------------------------------
            // тепер підтримуємо лише AppType==2
            //-------------------------------------------------

            if ((app["type"] | 0) != 2)
                return;

            if (!firstApp)
                out.print(",");

            firstApp = false;

            out.print("{");

            bool firstField = true;

            if (!handleAppByType(
                    app.as<JsonObject>(),
                    out,
                    firstField))
            {
                out.print("\"status\":\"UNKNOWN\"");
            }

            out.print("}");
        });

    out.print("]}");

    return readOk;
}
void handleAppStatus(
  AsyncWebServerRequest *request)
{

  // Під час чекання відповіді Apps Script пам'ять під TLS уже виділено — коротку відповідь віддаємо (2.1.10)
  if (wifiClientBusy && !cloudWaitingReply())
  {
    sendCors(request, 429);
    return;
  }

  static size_t sizeHint = 4096;

  ApiTimer timer("apps/status");

  sendJsonStream(request, sizeHint, [](Print& out) { return writeStatusJson(out); });
}
void handleCacheDump(AsyncWebServerRequest *request)
{
  AsyncResponseStream *response =
    request->beginResponseStream("application/json");

  DynamicJsonDocument doc(4096);

  JsonArray arr = doc.createNestedArray("cache");

  for (int i = 0; i < MAX_VALUES; i++)
  {
    ValueEntry &e = cache[i];

    if (e.key == 0) continue;   // пустий слот

    JsonObject obj = arr.createNestedObject();

    obj["key"] = e.key;
    obj["value"] = e.value;
    obj["ts"] = (uint32_t)e.lastSuccessTs;

    obj["online"] = e.online;
    obj["failCount"] = e.failCount;
  }

  serializeJson(doc, *response);
  request->send(response);
}

void handleCtrlCacheDump(AsyncWebServerRequest *request)
{
  if (!sendSdFile(request, CONTROL_FILE, "application/json"))
    request->send(200, "application/json", "{\"controls\":[]}");
}

// ===== /api/apps/history =====

#define HISTORY_STEP       2     // кожна друга точка ключа — 10 хв, ~8 КБ за добу
#define HISTORY_SLICE_MS   100   // стільки один виклик тримає SdLock і задачу async_tcp
#define HISTORY_LOCK_MS    50    // чекання SdLock; зайнятий — RESPONSE_TRY_AGAIN
#define HISTORY_POINT_MAX  96    // байт на одну точку з комою, з запасом

// Стан віддачі між викликами filler-а; живе, поки живе відповідь
struct HistoryStream {
  char     path[32];
  uint32_t key = 0;
  uint32_t pos = 0;           // звідки читати файл наступним викликом
  int      matched = 0;       // рядків цього ключа — проріджуємо по них (BUG-28)
  bool     header = false;
  bool     eof = false;
  bool     done = false;
  bool     first = true;
  char     line[64];
  uint8_t  lineLen = 0;
  bool     lineTooLong = false;
  uint8_t  chunk[512];
};

// Рядок log.csv "ts,key,value,valid,online" → точка JSON, якщо ключ наш
static size_t historyPoint(HistoryStream& st, char* out, size_t room)
{
  st.line[st.lineLen] = 0;

  char* p = st.line;
  char* end;

  uint32_t ts = strtoul(p, &end, 10);
  if (*end != ',') return 0;

  uint32_t lineKey = strtoul(end + 1, &end, 10);
  if (*end != ',' || lineKey != st.key) return 0;

  float value = strtof(end + 1, &end);
  if (*end != ',') return 0;

  int valid = strtol(end + 1, &end, 10);
  if (*end != ',') return 0;

  int online = strtol(end + 1, &end, 10);

  if (st.matched++ % HISTORY_STEP != 0) return 0;

  int n = snprintf(out, room,
                   "%s{\"ts\":%u,\"value\":%.3f,\"valid\":%d,\"online\":%d}",
                   st.first ? "" : ",",
                   (unsigned)ts, value, valid, online);

  if (n <= 0 || (size_t)n >= room) return 0;

  st.first = false;
  return n;
}

static size_t historyFill(HistoryStream& st, char* buf, size_t maxLen)
{
  if (st.done) return 0;
  if (maxLen < HISTORY_POINT_MAX) return RESPONSE_TRY_AGAIN;

  size_t n = 0;

  if (!st.header)
  {
    const char* head = "{\"points\":[";
    n = strlen(head);
    memcpy(buf, head, n);
    st.header = true;
  }

  if (!st.eof)
  {
    SdLock sdGuard(HISTORY_LOCK_MS);
    if (!sdGuard) return n ? n : RESPONSE_TRY_AGAIN;

    File f = LittleFS.open(st.path, FILE_READ);

    if (!f || !f.seek(st.pos))
    {
      st.eof = true;
    }
    else
    {
      uint32_t t0 = millis();
      bool full = false;

      while (!full && millis() - t0 < HISTORY_SLICE_MS)
      {
        int r = f.read(st.chunk, sizeof(st.chunk));
        if (r <= 0)
        {
          st.eof = true;
          break;
        }

        for (int i = 0; i < r; i++)
        {
          char c = (char)st.chunk[i];
          st.pos++;

          if (c == '\n')
          {
            if (!st.lineTooLong)
              n += historyPoint(st, buf + n, maxLen - n);

            st.lineLen = 0;
            st.lineTooLong = false;

            // далі — з наступного символу наступним викликом
            if (maxLen - n < HISTORY_POINT_MAX)
            {
              full = true;
              break;
            }
          }
          else if (st.lineLen < sizeof(st.line) - 1)
          {
            st.line[st.lineLen++] = c;
          }
          else
          {
            st.lineTooLong = true;
          }
        }
      }
    }

    if (f) f.close();
  }

  if (st.eof)
  {
    // останній рядок без \n
    if (st.lineLen && !st.lineTooLong && maxLen - n >= HISTORY_POINT_MAX)
      n += historyPoint(st, buf + n, maxLen - n);
    st.lineLen = 0;

    if (maxLen - n >= 2)
    {
      memcpy(buf + n, "]}", 2);
      n += 2;
      st.done = true;
    }
  }

  // 0 закінчив би відповідь, а файл ще не дочитано: цей шматок без точок ключа
  return n ? n : RESPONSE_TRY_AGAIN;
}

void handleAppsHistory(AsyncWebServerRequest *request)
{
  if (!request->hasParam("key"))
  {
    request->send(400, "application/json",
                  "{\"error\":\"missing key\"}");
    return;
  }

  String keyStr = request->getParam("key")->value();
  uint32_t key = strtoul(keyStr.c_str(), nullptr, 10);

  // ===== DATE =====
  // формат:
  // ?date=today
  // або
  // ?date=150526

  String date = "today";

  if (request->hasParam("date"))
    date = request->getParam("date")->value();

  String path;

  if (date == "today")
  {
    path = APPLICATIONS_LOG;
  }
  else
  {
    path = String(SD_DIR_LOGS "/") + date + "a.csv";
  }

  if (path.length() >= sizeof(HistoryStream::path) || !LittleFS.exists(path))
  {
    request->send(404, "application/json",
                  "{\"error\":\"file not found\"}");
    return;
  }

  // log.csv — знімки всього кешу раз на 5 хв: ~45 ключів × 288 рядків, до ~450 КБ
  // за добу. Раніше весь файл читався побайтово (String на рядок) за один виклик у
  // задачі async_tcp — у другій половині дня довше 5 с, і WDT скидав контролер
  // (BUG-29). Тепер відповідь іде шматками: кожен виклик читає блоками під
  // SdLock не довше HISTORY_SLICE_MS і продовжує з місця, де зупинився.
  auto st = std::make_shared<HistoryStream>();
  strlcpy(st->path, path.c_str(), sizeof(st->path));
  st->key = key;

  AsyncWebServerResponse* response = request->beginChunkedResponse(
    "application/json",
    [st](uint8_t* buf, size_t maxLen, size_t index) -> size_t
    {
      return historyFill(*st, (char*)buf, maxLen);
    });

  // Графік застосунку з іншого контролера: головна сторінка цього контролера читає історію там (CORS)
  corsAddHeaders(request, response);
  request->send(response);
}
