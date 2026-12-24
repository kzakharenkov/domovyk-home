// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later

#include <Arduino.h>
#include "measurement.h"
#include "apptimecontrol.h"
#include "core.h"

std::vector<TimeValueState> TimeValueStates;
bool TimeValueStateDirty = true;
static bool app_enabled = true;
// Перечитуємо apps.json лише після змін застосунків (TimeValueStateDirty), а не щоразу, коли
// застосунків цього типу немає. Файл не прочитано (зайнятий) — спробуємо на наступному проході
void ensureTimeValueStatesLoaded() {
    if (!TimeValueStateDirty) return;

    TimeValueStateDirty = !loadTimeValuesKeys();
}

bool loadTimeValuesKeys()
{
    // Стан застосунку (з якого часу значення «працює») переносимо: збереження будь-якого застосунку
    // перечитує apps.json, і з чистим станом таймер починався заново — тривога знімалась сама («усунено»)
    std::vector<TimeValueState> prev;
    prev.swap(TimeValueStates);

    // Стан групи — за першим застосунком модуля, що в групі (як на головній сторінці),
    // а не за останнім: інакше «змішана» група вимикала модуль непомітно для інтерфейсу.
    bool groupSeen = false;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<1024> app;
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "time_control_value") != 0) return;


            const char* id = app["id"] | "";
            JsonObject inputs = app["inputs"];
            if (inputs.isNull() || inputs.size() == 0) return;

          
            JsonPair kv = *inputs.begin();
            uint32_t key = kv.value().as<uint32_t>();

            JsonObject alert = app["alert"];
            if (!alert.containsKey("id")) return;

            uint32_t alertKey = alert["id"].as<uint32_t>();

            JsonObject preset = app["preset"].as<JsonObject>();

            if (preset.isNull()) return;
            JsonObject group = app["group"].as<JsonObject>();

            if (!group.isNull())
            {
            if (!groupSeen) { app_enabled = group["enabled"] | true; groupSeen = true; }
            }

            TimeValueState vs;
            vs.appHash=appIdHash(id);
            vs.key = key;
            vs.alertKey = alertKey;
            vs.time_limit= preset["time"] | 0.0;
            vs.inverse = (preset["inverse"] | 0) != 0;
            vs.enabled=app["enabled"] | false;
            for (const auto& p : prev)
                if (p.appHash == vs.appHash && p.key == vs.key && p.inverse == vs.inverse)
                {
                    vs.active = p.active;
                    vs.startTs = p.startTs;
                    break;
                }
            TimeValueStates.push_back(vs);
        });

    // без групи — модуль увімкнений; файл не прочитано — стан не чіпаємо
    if (readOk && !groupSeen) app_enabled = true;
    return readOk;
}

void processTimeValuesLogic()
{

    static uint32_t lastRun = 0;
    if (millis() < 30000) return;   //Delay on controller start
    if (millis() - lastRun < 10000) return;
    lastRun = millis();

    ensureTimeValueStatesLoaded();   // BUG-1: тут бракувало () — застосунок не працював зовсім

    if (TimeValueStates.empty())  return;
    if (!app_enabled) return;
    
  for (auto& c : TimeValueStates)
    {
   
        float v;
        if (!c.enabled) continue;
        if (!getValue(c.key, v))continue;

    bool pumpOn = c.inverse ? (v < 0.5f) : (v > 0.5f);
    uint32_t now = time(nullptr);

    if (pumpOn) {

        if (!c.active) {
            c.active = true;
            c.startTs = now;
        }

        bool overrun = getOverrun(c);
        
        updateNotification(c.alertKey, overrun);

    }
    else {

        c.active = false;
        c.startTs = 0;
        // 🔥 скидаємо умову
      updateNotification(c.alertKey, false);
    }

    }
}
bool getOverrun(TimeValueState ps)
{
    if (ps.key == 0) return false;
    if (!ps.active) return false;

    uint32_t now = time(nullptr);
    uint32_t workTime = now - ps.startTs;

   return (workTime > ps.time_limit*60);
}
bool handleTimeValueStates(
    JsonObject app,
    Print& out,
    bool& firstField)
{
    const char* id =
        app["id"] | "";

    TimeValueState* ps =
        findTimeValueStateById(id);

    //-------------------------------------------------
    // Стан не знайдений
    //-------------------------------------------------
   writeCommonFields(app,out,firstField);
    if (!ps || ps->key == 0)
    {
        jsonString(
            out,
            firstField,
            "value",
            "--");

        jsonString(
            out,
            firstField,
            "status",
            "OFFLINE");

        jsonString(
            out,
            firstField,
            "icon",
            app["icon"] | "fa-triangle-exclamation");

        return true;
    }

    //-------------------------------------------------
    // Читаємо значення
    //-------------------------------------------------

    float value;

    bool hasValue =
        getValue(
            ps->key,
            value);

    if (!hasValue)
    {
        jsonString(
            out,
            firstField,
            "value",
            "--");

        jsonString(
            out,
            firstField,
            "status",
            "OFFLINE");

        jsonString(
            out,
            firstField,
            "icon",
            app["icon"] | "fa-triangle-exclamation");

        return true;
    }

    //-------------------------------------------------
    // Аналіз стану
    //-------------------------------------------------

    ValueEntry* ve =
        getEntry(ps->key);

    bool online =
        ve && ve->online;

    bool overrun =
        getOverrun(*ps);

    //-------------------------------------------------
    // JSON
    //-------------------------------------------------

    jsonUInt(
        out,
        firstField,
        "key",
        ps->key);

    jsonBool(
        out,
        firstField,
        "online",
        online);

    jsonFloat(
        out,
        firstField,
        "value",
        value);

    jsonString(
        out,
        firstField,
        "icon",
        app["icon"] | "fa-triangle-exclamation");

    if (!online)
    {
        jsonString(
            out,
            firstField,
            "status",
            "OFFLINE");
    }
    else if (overrun)
    {
        jsonString(
            out,
            firstField,
            "status",
            "WARN");
    }
    else
    {
        jsonString(
            out,
            firstField,
            "status",
            "OK");
    }

    return true;
}

TimeValueState* findTimeValueStateById(const char* id)
{
    uint32_t hash = appIdHash(id);

    for (auto& c : TimeValueStates)
    {
        if (c.appHash == hash)
            return &c;
    }

    return nullptr;
}
